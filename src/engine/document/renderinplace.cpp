// SPDX-License-Identifier: GPL-3.0-or-later
// Render in place and freeze (#116, docs/features/render-in-place.md): track.renderInPlace, track.freeze and
// track.unfreeze. Both render with mixdown.export, from a point inside the channel's strip, before they change the
// project, so a render is bit-identical to an export of the same range; then they change it in one undo step.
#include "engine/document/renderinplace.h"
#include "engine/audio/externalinstruments.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/channelformat.h"
#include "engine/document/channelsettings.h"
#include "engine/document/document.h"
#include "engine/document/extensions.h"
#include "engine/document/modulators.h"
#include "engine/document/projectmodel.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "engine/midi/devices.h"
#include "engine/time/tempomap.h"
#include "platform/files.h"
#include "platform/log.h"

#include <atomic>
#include <set>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		namespace fs = std::filesystem;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// Where what plays on a channel starts and ends, in the project's samples: its events and notes, and on an
		// instrument channel the notes of the MIDI channels that play it.
		struct Span
		{
			std::optional<time::Samples> start;
			time::Samples end = 0;
		};

		struct EventRender
		{
			time::Samples start = 0;
			time::Samples end = 0;
			std::vector<ObjectId> events;
		};

		// Whether all that the channel plays goes to the instrument, by its output or a MIDI send.
		bool playsInstrument(const RenderSnapshot& snapshot, const RenderChannel& channel, ObjectId instrument)
		{
			const bool output = channel.type == TrackType::Midi && channel.output.kind == RenderTarget::Kind::Channel &&
				snapshot.channels.at(static_cast<size_t>(channel.output.index)).id == instrument;
			return output ||
				std::any_of(channel.midiSendOutputs.begin(), channel.midiSendOutputs.end(), [&](int target)
					{ return target >= 0 && snapshot.channels.at(static_cast<size_t>(target)).id == instrument; });
		}

		// The same, or some of its drum sounds.
		bool feedsInstrument(const RenderSnapshot& snapshot, const RenderChannel& channel, ObjectId instrument)
		{
			return playsInstrument(snapshot, channel, instrument) ||
				std::any_of(channel.soundOutputs.begin(), channel.soundOutputs.end(),
					[instrument](const std::string& output) { return instrumentSoundOutput(output) == instrument; });
		}

		// Where the MIDI parts that play end, by id. A part whose notes a negative track delay (#2930) holds at the
		// project's start plays to the end of those, which can lie after its own end once moved (RenderPart::end).
		std::map<ObjectId, time::Samples> partEnds(const RenderSnapshot& snapshot)
		{
			std::map<ObjectId, time::Samples> ends;
			for (const RenderChannel& channel : snapshot.channels)
				for (const RenderPart& part : channel.midiParts)
					ends[part.id] = std::max(ends[part.id], part.end);
			return ends;
		}

		// The tracks that play into a side-chain input of a channel's plugins (#3008), as a source, by a route or a
		// send, or through other channels: a render of some of the channel's events still needs what they play.
		// ponytail: one that also plays the channel's instrument isn't among them, as its parts are what is selected;
		// its other parts don't reach the side-chain then.
		std::set<ObjectId> keyTracks(const Project& project, const RenderSnapshot& snapshot, ObjectId channel)
		{
			std::set<ObjectId> keys; // the channels that play into one directly
			const auto addSources = [&keys](const std::vector<SideChainSource>& sources)
			{
				for (const SideChainSource& source : sources)
					keys.insert(source.channel);
			};
			const Channel& rendered = project.channels.at(channel);
			addSources(rendered.instrumentSideChain);
			addSources(rendered.stripSideChain);
			for (const ObjectId slot : rendered.slots)
				addSources(project.slots.at(slot).sideChain);
			const auto into = [&project, channel](ObjectId destination, uint32_t input)
			{
				return routedObject(project, destination) == channel &&
					isSideChainDestination(project, destination, input);
			};
			for (const auto& [id, other] : project.channels)
			{
				const std::array<uint32_t, g_maxDirectRoutes>& inputs = other.directRouting.sideChainInputs;
				bool feeds = into(other.output, inputs[0]);
				for (size_t slot = 1; slot < g_maxDirectRoutes; ++slot)
					feeds = feeds || into(other.directRouting.destinations[slot - 1], inputs[slot]);
				for (const Send& send : other.sends)
					feeds = feeds || (send.on && into(send.destination, send.sideChainInput));
				if (other.format != ChannelFormat::None && feeds)
					keys.insert(id);
			}
			std::set<ObjectId> tracks;
			for (const RenderChannel& from : snapshot.channels)
				if (from.id != channel && !feedsInstrument(snapshot, from, channel) &&
					std::any_of(keys.begin(), keys.end(),
						[&project, &from](ObjectId key) { return routingLoops(project, key, from.id); }))
					tracks.insert(from.track);
			return tracks;
		}

		// Event and part boundaries, rather than note boundaries, define separate files and adjacent blocks.
		std::vector<EventRender> eventRenders(
			const Project& project, const RenderSnapshot& snapshot, const Track& track, const Json& parameters)
		{
			const std::string mode = parameters.value("mode", std::string("oneEvent"));
			std::set<ObjectId> selected;
			if (parameters.contains("events"))
				for (const auto& event : parameters.at("events"))
					selected.insert(event.get<ObjectId>());
			std::vector<EventRender> events;
			// Everything plays with its track's delay (#2930), and from the project's start on.
			const auto add = [&](ObjectId id, time::Samples start, time::Samples end)
			{
				start = std::max<time::Samples>(start, 0);
				if (!selected.empty() && selected.count(id) == 0)
					return;
				if (parameters.contains("start"))
				{
					start = std::max(start, parameters.at("start").get<time::Samples>());
					end = std::min(end, parameters.at("end").get<time::Samples>());
				}
				if (end > start)
					events.push_back({start, end, {id}});
			};
			std::map<ObjectId, time::Samples> inputs; // the tracks whose parts play here, with their delays
			// Where the parts end on their own tracks (partEnds): layers play them with delays of their own.
			std::map<ObjectId, time::Samples> ends;
			for (const auto& channel : snapshot.channels)
			{
				if (channel.track == track.id || feedsInstrument(snapshot, channel, track.channel))
					inputs[channel.track] = channel.delay;
				for (const RenderPart& part : channel.midiParts)
					if (const auto own = project.midiParts.find(part.id);
						own != project.midiParts.end() && own->second.track == channel.track)
						ends[part.id] = part.end;
				if (channel.track != track.id)
					continue;
				for (const auto& event : channel.audioEvents)
					if (project.audioEvents.at(event.id).part == 0 || selected.count(event.id) != 0)
					{
						const double ratio =
							snapshot.sampleRate / snapshot.media.at(static_cast<size_t>(event.media)).sampleRate;
						add(event.id, event.start,
							event.start +
								static_cast<time::Samples>(std::llround(static_cast<double>(event.length) * ratio)));
					}
			}
			const auto parts = [&](const auto& collection)
			{
				for (const auto& [id, part] : collection)
					if (const auto input = inputs.find(part.track); input != inputs.end())
					{
						auto end = part.position;
						end.value += part.length;
						const time::Samples from =
							time::toSamples(part.position, project.tempo, project.sampleRate) + input->second;
						time::Samples to = time::toSamples(end, project.tempo, project.sampleRate) + input->second;
						if (const auto played = ends.find(id); from < 0 && played != ends.end())
							to = std::max(to, played->second);
						add(id, from, to);
					}
			};
			parts(project.audioParts);
			parts(project.midiParts);
			std::sort(events.begin(), events.end(), [](const auto& a, const auto& b)
				{ return std::tie(a.start, a.end, a.events) < std::tie(b.start, b.end, b.events); });
			std::vector<EventRender> groups;
			for (auto& event : events)
			{
				if (groups.empty() || mode == "separateEvents" ||
					(mode == "blockEvents" && event.start > groups.back().end))
				{
					groups.push_back(std::move(event));
				}
				else
				{
					groups.back().end = std::max(groups.back().end, event.end);
					groups.back().events.insert(groups.back().events.end(), event.events.begin(), event.events.end());
				}
			}
			return groups;
		}

		// Before the fader solo doesn't matter (#2287), but solo makes the channels it doesn't hear quiet, and the
		// compile leaves out the parts of quiet MIDI tracks and turns down the pre-fader sends of quiet channels
		// (markSilent in rendersnapshot.cpp), which play into the rendered tracks. With a channel soloed, renders take
		// what plays from the project compiled without solo, and render that project. The editors' solos (Solo
		// Instrument's Project::soloNotes, Solo Editor's Project::soloParts) leave out notes and events of the live
		// snapshot as well, so renders don't follow them either, nor the lanes' solo or the editors' track loops.
		struct WithoutSolo
		{
			std::optional<Project> project; // without solo; none if nothing is soloed
			std::unique_ptr<const RenderSnapshot> compiled;
			const RenderSnapshot* snapshot = nullptr; // compiled, or the live one if nothing is soloed
		};

		// changed: whether project isn't the one that live plays (playThroughInstruments).
		WithoutSolo withoutSolo(const Project& project, const RenderSnapshot& live, bool changed = false)
		{
			WithoutSolo result;
			result.snapshot = &live;
			if (!changed && project.soloNotes.empty() && !project.soloParts && project.trackLoops.empty() &&
				std::none_of(project.channels.begin(), project.channels.end(),
					[](const auto& entry) { return entry.second.solo; }) &&
				std::none_of(project.trackById.begin(), project.trackById.end(),
					[](const auto& entry) { return entry.second.solo || !entry.second.soloLanes.empty(); }))
				return result;
			Project unsoloed = project;
			for (auto& entry : unsoloed.channels)
				entry.second.solo = false;
			for (auto& entry : unsoloed.trackById)
			{
				entry.second.solo = false;
				entry.second.soloLanes.clear();
			}
			unsoloed.soloNotes.clear();
			unsoloed.soloParts.reset();
			unsoloed.trackLoops.clear();
			result.compiled = compile(unsoloed, live.revision);
			result.snapshot = result.compiled.get();
			result.project = std::move(unsoloed);
			return result;
		}

		// What the render of one channel plays: the project, with what plays into its external instrument's hardware
		// past its track (playThroughInstruments), and without solo.
		struct RenderedProject
		{
			std::optional<Project> routed; // none if nothing does
			std::optional<WithoutSolo> own;
		};

		RenderedProject renderedProject(const Project& project, const RenderSnapshot& live,
			const std::vector<ObjectId>& channels, const HardwarePorts& ports)
		{
			RenderedProject result;
			if (ports.instruments.empty())
				return result;
			Project routed = project;
			if (!playThroughInstruments(routed, channels, ports))
				return result;
			result.own = withoutSolo(routed, live, true);
			result.routed = std::move(routed);
			return result;
		}

		Span spanOf(const RenderSnapshot& snapshot, ObjectId channel)
		{
			Span span;
			const auto add = [&span](time::Samples start, time::Samples end)
			{
				if (end <= 0)
					return; // a track delay moved it before the project's start, where it doesn't play
				start = std::max<time::Samples>(start, 0);
				span.start = std::min(span.start.value_or(start), start);
				span.end = std::max(span.end, end);
			};
			for (const RenderChannel& candidate : snapshot.channels)
			{
				// MIDI tracks play an instrument through their output, a MIDI send or drum sounds: their notes count.
				const bool own = candidate.id == channel;
				if (!own && !feedsInstrument(snapshot, candidate, channel))
					continue;
				if (own)
					for (const RenderAudioEvent& event : candidate.audioEvents)
					{
						const double ratio =
							snapshot.sampleRate / snapshot.media[static_cast<size_t>(event.media)].sampleRate;
						add(event.start,
							event.start +
								static_cast<time::Samples>(std::llround(static_cast<double>(event.length) * ratio)));
					}
				// Of a track that only plays drum sounds here, the notes of those.
				const bool all = own || playsInstrument(snapshot, candidate, channel);
				for (const RenderNote& note : candidate.notes)
					if (all ||
						(note.output > 0 &&
							instrumentSoundOutput(candidate.soundOutputs.at(note.output - 1)) == channel))
						add(note.start, note.end);
				if (candidate.layerFeed) // a layer's notes that play through its source's inserts or mute lane
					for (const RenderNote& note : candidate.layerFeed->notes)
						add(note.start, note.end);
			}
			return span;
		}

		bool completePath(const Json& parameters)
		{
			const std::string processing = parameters.value("processing", std::string());
			return processing == "completeSignalPath" || processing == "completeSignalPathMasterFx";
		}

		// The complete signal path of a channel (reference manual pp. 1472-1473): the channels it plays or sends into,
		// direct routes, split outputs and plugins' side-chain inputs (#74) included, and those that they play or send
		// into, and the output bus its output ends in, or 0.
		struct SignalPath
		{
			std::set<ObjectId> channels;
			ObjectId bus = 0;
		};

		SignalPath signalPath(const Project& project, ObjectId channel)
		{
			SignalPath path;
			std::vector<ObjectId> pending{channel};
			while (!pending.empty())
			{
				const ObjectId next = routedObject(project, pending.back());
				const auto found = project.channels.find(next);
				pending.pop_back();
				for (const Bus& bus : project.busses)
					if (bus.id == next && bus.direction == BusDirection::Output && bus.parent != 0)
						pending.push_back(bus.parent);
				if (found == project.channels.end() || !path.channels.insert(found->first).second)
					continue;
				pending.push_back(found->second.output);
				pending.insert(pending.end(), found->second.directRouting.destinations.begin(),
					found->second.directRouting.destinations.end());
				for (const Send& send : found->second.sends)
					if (send.on)
						pending.push_back(send.destination);
				for (const ObjectId id : found->second.slots)
				{
					const Slot& slot = project.slots.at(id);
					pending.push_back(slot.splitLeft);
					pending.push_back(slot.splitRight);
				}
			}
			path.channels.erase(channel);
			ObjectId output = project.channels.at(channel).output;
			for (size_t hop = 0; hop < project.channels.size() + project.busses.size(); ++hop)
			{
				if (const auto found = project.channels.find(routedObject(project, output));
					found != project.channels.end())
				{
					output = found->second.output;
					continue;
				}
				const auto child = std::find_if(project.busses.begin(), project.busses.end(),
					[output](const Bus& bus) { return bus.id == output && bus.parent != 0; });
				if (child == project.busses.end())
					break;
				output = child->parent;
			}
			if (std::any_of(project.busses.begin(), project.busses.end(),
					[output](const Bus& bus) { return bus.id == output && bus.direction == BusDirection::Output; }))
				path.bus = output;
			return path;
		}

		// The hosted instruments whose side-chain input the audio of a channel goes into (#74), directly or through
		// other channels.
		std::set<ObjectId> instrumentsOnPath(const Project& project, ObjectId channel)
		{
			std::set<ObjectId> instruments;
			const auto add = [&](ObjectId destination, uint32_t input = 0)
			{
				if (input < g_stripSideChainInput && project.channels.count(destination) != 0 &&
					isSideChainDestination(project, destination))
					instruments.insert(destination);
			};
			std::set<std::pair<ObjectId, size_t>> automated; // the tracks' direct routing slots that a lane switches
			for (const auto& [id, lane] : project.automation)
				if (lane.target.type == AutomationTargetType::DirectRoute &&
					readsAutomation(lane, project.automationSettings) && !lane.points.empty())
					automated.insert({lane.track, lane.target.number});
			for (const auto& [id, each] : project.channels)
			{
				for (const SideChainSource& source : each.instrumentSideChain)
					if (routingLoops(project, source.channel, channel))
						add(id);
				if (!routingLoops(project, id, channel))
					continue;
				for (size_t slot = 0; slot < g_maxDirectRoutes; ++slot)
					if (((each.directRouting.actives >> slot) & 1) != 0 || automated.count({each.track, slot + 1}) != 0)
						add(slot == 0 ? each.output : each.directRouting.destinations[slot - 1],
							each.directRouting.sideChainInputs[slot]);
				for (const Send& send : each.sends)
					if (send.on)
						add(send.destination, send.sideChainInput);
			}
			return instruments;
		}

		// What the complete signal path of a channel leaves out of other tracks.
		struct LeftOut
		{
			// The tracks that play into the channel in no way, such as that of a plugin whose side-chain input it plays
			// into (#74): their own events and parts.
			std::set<ObjectId> silent;
			// Those of them that play an instrument the channel's audio goes through: their parts are in the render, as
			// an instrument may let the audio through only while a note plays (reference manual p. 996). And those
			// whose notes restart a modulator of the channel or of what it plays into (#187).
			std::set<ObjectId> notes;
		};

		LeftOut leftOut(const Project& project, ObjectId channel)
		{
			LeftOut result;
			const std::set<ObjectId> instruments = instrumentsOnPath(project, channel);
			for (const auto& [id, track] : project.trackById)
			{
				const ObjectId from = track.channel;
				if (from == 0 || routingLoops(project, channel, from))
					continue;
				result.silent.insert(id);
				if (std::any_of(instruments.begin(), instruments.end(),
						[&project, from](ObjectId instrument) { return midiEventLoops(project, instrument, from); }))
					result.notes.insert(id);
			}
			const std::set<ObjectId> path = signalPath(project, channel).channels;
			for (const Modulator& modulator : project.modulators)
				if (retriggeredByNotes(modulator) && result.silent.count(modulator.trigger) != 0 &&
					(result.silent.count(modulator.track) == 0 || result.notes.count(modulator.track) != 0 ||
						path.count(project.trackById.at(modulator.track).channel) != 0))
					result.notes.insert(modulator.trigger);
			return result;
		}

		// Solos a channel so that the output busses play only what it plays into them. Solo alone also keeps two kinds
		// of channels heard on all of their outputs: those that play into it (through a send or a side-chain, say),
		// which here play nowhere else, and those that it only keys as a side-chain source of an insert or that record
		// from it without monitoring it, which here take nothing from it, so that they aren't heard. One that can
		// monitor it passes it on, and so does a hosted instrument it is a source of, on its returns too. The returns
		// of the channel's own instrument (#73) are channels of their own, which solo would keep heard with it: they
		// are disconnected. What the other tracks play themselves is left out by leftOutTracks.
		// An output bus's inserts keep their side-chain sources: solo doesn't keep those heard.
		// ponytail: a slot's split output keeps both sides if one of them plays into the channel.
		void isolate(Project& project, ObjectId channel)
		{
			for (auto& [id, other] : project.channels)
				if (other.instrumentOutput.channel == channel)
					other.instrumentOutput = {};
			std::map<ObjectId, bool> known;
			const auto leads = [&project, &known, channel](ObjectId from)
			{
				const auto [found, added] = known.try_emplace(from, false);
				if (added)
					found->second = from != 0 && routingLoops(project, channel, from);
				return found->second;
			};
			std::set<ObjectId> path = signalPath(project, channel).channels;
			path.merge(instrumentsOnPath(project, channel));
			// Outputs go to a bus that nothing hears instead of nowhere: its format keeps the channel's panner, which
			// post-fader side-chains come after. One per slot, as a slot that repeats another's destination is dropped.
			std::map<std::pair<ChannelFormat, size_t>, ObjectId> unheard;
			const auto divert = [&project, &unheard, &leads](ObjectId& destination, size_t slot)
			{
				if (destination == 0 || leads(destination))
					return;
				ChannelFormat format = ChannelFormat::Stereo;
				if (const auto played = project.channels.find(routedObject(project, destination));
					played != project.channels.end())
					format = played->second.format;
				for (const Bus& bus : project.busses)
					if (bus.id == destination)
						format = bus.format;
				ObjectId& bus = unheard[{format, slot}];
				if (bus == 0)
				{
					Bus added;
					added.id = project.newId();
					added.name = "Unheard";
					added.format = format;
					bus = added.id;
					project.busses.push_back(std::move(added));
				}
				destination = bus;
			};
			for (auto& [id, slot] : project.slots)
				if (slot.channel != channel && path.count(slot.channel) == 0 && !isBus(project, slot.channel) &&
					!leads(slot.channel))
					slot.clearSideChain();
			for (auto& [id, other] : project.channels)
			{
				other.solo = id == channel;
				other.soloDefeat = false;
				if (id == channel || path.count(id) != 0)
					continue;
				if (!leads(id))
				{
					other.clearInstrumentSideChain();
					other.stripSideChain.clear();
					if (!other.monitor && !other.recordEnable)
						other.input = 0;
				}
				else if (other.format != ChannelFormat::None)
				{
					divert(other.output, 0);
					for (size_t slot = 1; slot < g_maxDirectRoutes; ++slot)
						divert(other.directRouting.destinations[slot - 1], slot);
					for (Send& send : other.sends)
						if (!leads(send.destination))
							send.destination = 0;
				}
			}
			for (auto& [id, track] : project.trackById) // soloed folders
				track.solo = false;
		}

		const Track& renderable(const Project& project, ObjectId id, bool allowRack = false)
		{
			const auto track = project.trackById.find(id);
			require(track != project.trackById.end(), "there is no track " + std::to_string(id));
			require(track->second.type == TrackType::Audio || track->second.type == TrackType::Instrument ||
					(allowRack && track->second.type == TrackType::RackInstrument),
				(allowRack ? "only audio tracks, instrument tracks and standalone rack returns freeze/unfreeze; track "
						   : "only audio and instrument tracks render; track ") +
					std::to_string(id) + " is unsupported");
			return track->second;
		}

		std::vector<ObjectId> trackList(const Json& parameters)
		{
			auto ids = parameters.at("tracks").get<std::vector<ObjectId>>();
			// Kept here too: render helpers also run handlers directly, without the command schema validator.
			require(!ids.empty(), "tracks must not be empty");
			std::vector<ObjectId> sorted = ids;
			std::sort(sorted.begin(), sorted.end());
			require(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end(), "tracks names a track twice");
			return ids;
		}

		// Freeze and unfreeze the instrument and its output returns together, whichever of them was selected.
		std::vector<std::vector<ObjectId>> freezeGroups(const Project& project, const Json& parameters)
		{
			std::vector<std::vector<ObjectId>> groups;
			std::set<ObjectId> owners;
			for (const ObjectId id : trackList(parameters))
			{
				const Track& track = renderable(project, id, true);
				const Channel& channel = project.channels.at(track.channel);
				const ObjectId owner =
					channel.instrumentOutput.channel == 0 ? channel.id : channel.instrumentOutput.channel;
				if (!owners.insert(owner).second)
					continue;
				std::vector<ObjectId> group{project.channels.at(owner).track};
				for (const auto& [returnId, output] : project.channels)
					if (output.instrumentOutput.channel == owner)
						group.push_back(output.track);
				groups.push_back(std::move(group));
			}
			return groups;
		}

		// Where the slots begin that aren't in the file, so that the new track gets copies: dry has none in it, Channel
		// Settings those before the fader.
		size_t firstCopiedSlot(const Channel& channel, const std::string& processing)
		{
			return processing == "dry" ? 0 : std::min(channel.preFaderSlots, channel.slots.size());
		}

		// A file name from a track's name.
		std::string fileNameOf(const Track& track)
		{
			return track.name.empty() ? "Track " + std::to_string(track.id) : track.name;
		}

		// The tail in seconds after a range that ends at end: tail, or tailBars bars of the signature there, at the
		// tempo there and after (Tail Mode, reference manual p. 1473).
		double tailAfter(const Project& project, const Json& parameters, time::Samples end)
		{
			if (!parameters.contains("tailBars"))
				return parameters.value("tail", 0.0);
			const double seconds = static_cast<double>(end) / project.sampleRate;
			const double tick = project.tempo.toTicksExact(seconds);
			const time::TimeSignature signature = project.signatures.signatureAt(static_cast<time::Ticks>(tick));
			const double bar = static_cast<double>(time::g_ticksPerQuarter) * 4.0 * signature.numerator /
				static_cast<double>(signature.denominator);
			return project.tempo.toSecondsExact(tick + (parameters.at("tailBars").get<double>() * bar)) - seconds;
		}

		// Mix down to One Audio File (reference manual p. 1473): sums the files, rendered from one start, into a new
		// file in format, as long as the longest. Integer formats round without dither.
		Json mixFiles(
			const std::vector<std::string>& paths, const fs::path& path, const std::string& format, double rate)
		{
			constexpr std::array<std::pair<const char*, SampleFormat>, 5> formats = {
				{{"int16", SampleFormat::Int16}, {"int24", SampleFormat::Int24}, {"int32", SampleFormat::Int32},
					{"float32", SampleFormat::Float32}, {"float64", SampleFormat::Float64}}};
			std::vector<std::unique_ptr<AudioFileReader>> readers;
			readers.reserve(paths.size());
			for (const std::string& file : paths)
				readers.push_back(AudioFileReader::open(file));
			const int channels = readers.front()->info().channels;
			for (const auto& reader : readers)
				require(reader->info().channels == channels, "the tracks to mix down put out different formats");
			WriteOptions options;
			for (const auto& [name, value] : formats)
				if (format == name)
					options.sampleFormat = value;
			options.sampleRate = rate;
			options.channels = channels;
			const auto writer = AudioFileWriter::create(path.u8string(), options);
			constexpr size_t chunk = 4096;
			const auto width = static_cast<size_t>(channels);
			std::vector<float> sum(chunk * width);
			std::vector<float> read(chunk * width);
			time::Samples frames = 0;
			for (size_t got = chunk; got == chunk;)
			{
				got = 0;
				std::fill(sum.begin(), sum.end(), 0.0f);
				for (const auto& reader : readers) // in the tracks' order, so the sum is the same every time
				{
					const size_t n = reader->read(read.data(), chunk);
					for (size_t i = 0; i < n * width; ++i)
						sum[i] += read[i];
					got = std::max(got, n);
				}
				writer->write(sum.data(), got);
				frames += static_cast<time::Samples>(got);
			}
			writer->close();
			return {{"path", path.u8string()}, {"frames", frames}};
		}
	}

	bool lockedByFreeze(const Project& project, const Channel& channel)
	{
		const auto frozen = [&project](ObjectId track)
		{
			const auto found = project.trackById.find(track);
			return found != project.trackById.end() && found->second.frozen.has_value();
		};
		if (frozen(channel.track))
			return true;
		const auto track = project.trackById.find(channel.track);
		if (track == project.trackById.end() || track->second.type != TrackType::Midi)
			return false;
		const auto output = project.channels.find(channel.output);
		return output != project.channels.end() && frozen(output->second.track);
	}

	ObjectId signalPathBus(const Project& project, ObjectId channel)
	{
		return project.channels.count(channel) == 0 ? channel : signalPath(project, channel).bus;
	}

	Json leftOutTracks(const Project& project, ObjectId channel)
	{
		if (project.channels.count(channel) == 0)
			return Json::object();
		const LeftOut left = leftOut(project, channel);
		return {{"silentTracks", left.silent}, {"noteTracks", left.notes}};
	}

	Project completeSignalPath(Project project, ObjectId channel, bool masterFx)
	{
		// An output bus plays what it plays, with the solos there are.
		if (project.channels.count(channel) != 0)
			isolate(project, channel);
		if (masterFx)
			return project;
		std::set<ObjectId> plain;
		for (Bus& bus : project.busses)
			if (bus.parent == 0 && bus.direction == BusDirection::Output)
			{
				plain.insert(bus.id);
				bus.volume = 0.0;
				bus.sections = ChannelSections{};
				for (const ObjectId slot : bus.slots)
					project.slots.erase(slot);
				bus.slots.clear();
			}
		for (auto lane = project.automation.begin(); lane != project.automation.end();)
			lane = plain.count(lane->second.bus) != 0 ? project.automation.erase(lane) : std::next(lane);
		return project;
	}

	HardwarePorts hardwarePorts(const Json& externalInstruments, const Json& midiDevices)
	{
		HardwarePorts ports;
		ports.devices = midi::deviceOutputs(midiDevices);
		for (const auto& [name, instrument] : externalInstruments.items())
			if (const auto port = ports.devices.find(instrument.value("midiDevice", std::string()));
				port != ports.devices.end())
				ports.instruments[name] = port->second;
		return ports;
	}

	bool playThroughInstruments(
		Project& project, const std::vector<ObjectId>& objects, const HardwarePorts& ports, const RenderSnapshot* live)
	{
		const auto quiet = [live](ObjectId channel)
		{
			return live != nullptr &&
				std::any_of(live->channels.begin(), live->channels.end(),
					[channel](const RenderChannel& each) { return each.id == channel && each.quiet; });
		};
		// Instruments that share a device: one sends it the notes, which the returns of all of them bring back.
		std::map<std::string, ObjectId> instruments; // by port
		std::map<ObjectId, std::string> own;         // the port of each
		for (const auto& [id, channel] : project.channels)
		{
			const std::optional<std::string> name = externalInstrumentName(channel.instrument);
			if (!name || !channel.instrumentActive || quiet(id))
				continue;
			const auto port = ports.instruments.find(*name);
			const auto track = project.trackById.find(channel.track);
			if (port == ports.instruments.end() ||
				(track != project.trackById.end() && (track->second.frozen || !track->second.enabled)))
				continue;
			if (std::any_of(objects.begin(), objects.end(),
					[&project, from = id](ObjectId object) { return routingLoops(project, object, from); }))
			{
				instruments.try_emplace(port->second, id);
				own[id] = port->second;
			}
		}
		if (instruments.empty())
			return false;
		bool changed = false;
		const auto instrumentAt = [&instruments](const std::string& port) -> ObjectId
		{
			const auto found = instruments.find(port);
			return found == instruments.end() ? 0 : found->second;
		};
		for (auto& [id, channel] : project.channels)
		{
			const auto track = project.trackById.find(channel.track);
			const bool midiTrack = track != project.trackById.end() && track->second.type == TrackType::Midi;
			if (quiet(id))
				continue;
			std::string port = channel.midiPort;
			if (midiTrack && port.empty() && channel.output == 0)
				if (const auto device = ports.devices.find(channel.device); device != ports.devices.end())
					port = device->second;
			if (const ObjectId instrument = midiTrack ? instrumentAt(port) : 0; instrument != 0)
			{
				channel.midiPort.clear();
				channel.output = instrument;
				changed = true;
			}
			for (midi::EffectSlot& send : channel.midiSends.slots)
			{
				ObjectId instrument = send.on && !channel.midiSends.bypass ? instrumentAt(send.port) : 0;
				if (instrument == 0)
					continue;
				changed = true;
				// A send to the port that the track plays to anyway merges with its output, as in playback: the compile
				// takes one to the track's own instrument for that.
				if (const auto played = own.find(id); played != own.end() && played->second == send.port)
					instrument = id;
				const bool merges = instrument == id || (midiTrack && instrument == channel.output);
				send.port.clear();
				// Where the instrument's audio reaches the sending track the send would close a loop, and the compile
				// would play it on the track's own instrument.
				send.on = merges || !midiEventLoops(project, id, instrument);
				if (!send.on)
					continue;
				send.output = instrument;
				send.followsMute = !midiTrack && !merges;
			}
		}
		std::map<ObjectId, std::vector<size_t>> sounds; // that play to an instrument now, by map
		for (auto& [id, map] : project.drumMaps)
			for (size_t i = 0; i < map.sounds.size(); ++i)
				if (const ObjectId instrument = instrumentAt(map.sounds.at(i).output); instrument != 0)
				{
					map.sounds.at(i).output = std::to_string(instrument);
					sounds[id].push_back(i);
					changed = true;
				}
		if (sounds.empty())
			return changed;
		// As with the sends, those of a track that the instrument's audio reaches are left out. Tracks share maps, so
		// such a track gets a copy in which they are muted. Its id is the track's, which no map has: a new one would
		// differ each time the render locks compare their input.
		for (const ObjectId id : project.trackOrder())
		{
			Track& track = project.trackById.at(id);
			const auto found = sounds.find(track.drumMap);
			if (found == sounds.end())
				continue;
			const auto played = own.find(track.channel);
			const ObjectId device = played != own.end() ? instrumentAt(played->second) : 0;
			DrumMap map = project.drumMaps.at(track.drumMap);
			std::map<ObjectId, bool> loops;
			bool muted = false;
			for (const size_t i : found->second)
			{
				DrumSound& sound = map.sounds.at(i);
				const ObjectId instrument = instrumentSoundOutput(sound.output);
				// To the device that the track's own instrument plays: the compile plays it there.
				if (sound.mute || instrument == device)
					continue;
				const auto [loop, added] = loops.try_emplace(instrument, false);
				if (added)
					loop->second = midiEventLoops(project, track.channel, instrument);
				sound.mute = loop->second;
				muted = muted || sound.mute;
			}
			if (!muted)
				continue;
			map.id = id;
			track.drumMap = id;
			project.drumMaps[id] = std::move(map);
		}
		return changed;
	}

	struct ProjectModel::TrackRender
	{
		HardwarePorts ports; // as they are when the render starts
		Json parameters;
		bool freeze = false;
		std::vector<ObjectId> tracks;
		std::vector<ObjectId> lockedTracks;
		std::vector<time::Samples> starts;
		std::vector<time::Samples> ends;
		std::vector<Jobs::Work> work;
		std::vector<Json> files;
		Json input;
		std::set<ObjectId> inputObjects;
		// Mix down to One Audio File: the files go into one of this name (a free one), and then away; or empty.
		fs::path mixdown;
		std::string sampleFormat;
		double sampleRate = 0.0;
		// Range Tool Splits Partly Selected Events when the render started: Mute Source Events of a range cuts the
		// events at its edges (range.set).
		bool splitSourceEvents = false;
		// The rendered tracks by their delay when the render started, which says where the events lie that play in the
		// range, for Mute Source Events of it.
		std::map<time::Samples, std::vector<ObjectId>> delays;
		uint64_t job = 0;
		// What the hosted inserts that the new tracks get (firstCopiedSlot) held at the command. A save while it
		// renders replaces what the instances saved last.
		plugins::SlotInstances::LiveStates states;
		std::atomic<bool> ready{false};
	};

	Json ProjectModel::renderInput(const Project& edited, const TrackRender& render)
	{
		// What plays into the hardware of the rendered external instruments past their tracks is in the render too.
		std::optional<Project> routed;
		if (!render.ports.instruments.empty())
		{
			std::vector<ObjectId> channels;
			for (const ObjectId id : render.tracks)
				if (const auto track = edited.trackById.find(id); track != edited.trackById.end())
					channels.push_back(track->second.channel);
			routed = edited;
			if (!playThroughInstruments(*routed, channels, render.ports))
				routed.reset();
		}
		const Project& project = routed ? *routed : edited;
		const auto snapshot = compile(project, 0);
		const Json whole = toJson(project);
		Json input = Json::object();
		const bool complete = !render.freeze && completePath(render.parameters);
		const bool preFader = !complete;
		// A mixdown with Channel Settings renders after the panners (track.renderInPlace).
		const bool panned = preFader && !render.freeze && render.parameters.value("mixdown", false);
		for (const char* key : {"sampleRate", "tempo", "panLaw", "rootKey", "transpose", "autoFades"})
			if (whole.contains(key))
				input[key] = whole.at(key);
		if (complete) // the output bus the complete signal path ends in, its settings with + Master FX
		{
			input["busses"] = whole.at("busses");
			for (const Bus& bus : project.busses)
				for (const ObjectId slot : bus.slots)
					input["slots"].push_back(toJson(project.slots.at(slot)));
		}
		std::set<ObjectId> tracks;
		std::map<ObjectId, std::set<size_t>> ranges;
		for (size_t i = 0; i < render.tracks.size(); ++i)
		{
			const auto track = project.trackById.find(render.tracks[i]);
			if (track == project.trackById.end())
				return nullptr;
			tracks.insert(track->first);
			ranges[track->first].insert(i);
			if (complete)
			{
				for (const ObjectId channel : signalPath(project, track->second.channel).channels)
					tracks.insert(project.channels.at(channel).track);
				// The tracks whose events or parts are in the render.
				const LeftOut left = leftOut(project, track->second.channel);
				for (const auto& [id, other] : project.trackById)
					if (other.channel != 0 && (left.silent.count(id) == 0 || left.notes.count(id) != 0))
					{
						tracks.insert(id);
						ranges[id].insert(i);
					}
			}
			// MIDI outputs, MIDI sends and drum sounds can feed a rendered instrument from another track.
			for (const auto& channel : snapshot->channels)
			{
				if (feedsInstrument(*snapshot, channel, track->second.channel))
				{
					tracks.insert(channel.track);
					ranges[channel.track].insert(i);
				}
			}
		}

		for (const ObjectId id : tracks)
		{
			const Track& track = project.trackById.at(id);
			Json value = toJson(track);
			for (const char* key : {"name", "color", "picture", "nameList", "groupEditing", "versions", "activeVersion",
					 "eventType", "soloLanes", "recordFolder"})
				value.erase(key);
			input["tracks"].push_back(value);
			Json channel = toJson(project.channels.at(track.channel));
			for (const char* key : {"notes", "listen", "solo", "soloDefeat", "monitor", "recordEnable", "input",
					 "inputChannel", "midiInput", "inputTransformer"})
				channel.erase(key);
			// What an instrument track sends to a port is silent while its mute is on.
			const auto& sends = project.channels.at(track.channel).midiSends.slots;
			const bool muteCounts =
				std::any_of(sends.begin(), sends.end(), [](const midi::EffectSlot& send) { return send.followsMute; });
			if (preFader && track.type != TrackType::Midi)
			{
				for (const char* key : {"volume", "sends"})
					channel.erase(key);
				if (!muteCounts)
					channel.erase("mute");
				if (!panned)
					for (const char* key : {"pan", "panner", "channelPanner", "panLeft", "panRight", "panBypass",
							 "surround", "speakerStates", "converter"})
						channel.erase(key);
			}
			if (render.freeze)
			{
				channel.erase("eq");
				channel.erase("strip");
			}
			input["channels"].push_back(channel);
			// Detect changes to the set of returns even when the new return wasn't locked at the start.
			if (render.freeze)
				for (const auto& [returnId, played] : project.channels)
					if (played.instrumentOutput.channel == track.channel)
						input["outputs"].push_back({{"channel", returnId}, {"output", played.instrumentOutput.output}});
			for (const ObjectId slot : project.channels.at(track.channel).slots)
				input["slots"].push_back(toJson(project.slots.at(slot)));
			for (const auto& [laneId, lane] : project.automation)
				if (lane.track == id)
				{
					const auto type = lane.target.type;
					const bool pan = type == AutomationTargetType::Pan || type == AutomationTargetType::PanLeft ||
						type == AutomationTargetType::PanRight ||
						(type == AutomationTargetType::Strip && isSurroundPan(lane.target.parameter));
					const bool fader = type == AutomationTargetType::Volume ||
						(type == AutomationTargetType::Mute && !muteCounts) || (pan && !panned);
					if (!preFader || track.type == TrackType::Midi || !fader)
						input["automation"].push_back(toJson(lane));
				}
		}
		std::set<ObjectId> maps;
		std::set<ObjectId> articulations;
		std::set<ObjectId> patterns;
		for (const auto id : tracks)
		{
			maps.insert(project.trackById.at(id).drumMap);
			articulations.insert(project.trackById.at(id).articulationMap);
		}
		// Tracks without a range are on the signal path only, which leaves out what they play themselves.
		for (const auto& [id, part] : project.midiParts)
			if (ranges.count(part.track) != 0 && part.pattern != 0)
				patterns.insert(part.pattern);
		for (const auto& [key, ids] : std::vector<std::pair<std::string, std::set<ObjectId>>>{
				 {"drumMaps", maps}, {"articulationMaps", articulations}, {"patterns", patterns}})
			for (const auto& item : whole.at(key))
				if (ids.count(item.at("id").get<ObjectId>()) != 0)
					input[key].push_back(item);
		std::set<ObjectId> events;
		for (const auto& channel : snapshot->channels)
			if (ranges.count(channel.track) != 0)
				for (const auto& event : channel.audioEvents)
				{
					const auto& media = snapshot->media.at(static_cast<size_t>(event.media));
					const auto length = static_cast<time::Samples>(
						std::llround(static_cast<double>(event.length) * snapshot->sampleRate / media.sampleRate));
					for (const size_t i : ranges.at(channel.track))
						if (event.start < render.ends[i] && event.start + length > render.starts[i])
							events.insert(event.id);
				}
		for (const ObjectId id : events)
		{
			const auto found = project.audioEvents.find(id);
			if (found == project.audioEvents.end())
				continue; // the synthetic event of a frozen track
			const AudioEvent& event = found->second;
			input["events"].push_back(toJson(event));
			if (event.part != 0)
				input["audioParts"].push_back(toJson(project.audioParts.at(event.part)));
			const Clip& clip = project.clips.at(event.clip);
			input["clips"].push_back(toJson(project, clip));
			input["media"].push_back(toJson(project.media.at(clip.media)));
		}
		std::map<ObjectId, time::Samples> delays; // by track
		for (const auto& channel : snapshot->channels)
			delays[channel.track] = channel.delay;
		const std::map<ObjectId, time::Samples> ends = partEnds(*snapshot);
		for (const auto& [id, part] : project.midiParts)
			if (ranges.count(part.track) != 0)
			{
				const time::Samples delay = delays[part.track];
				const auto start =
					time::rebase(part.position, time::TimeBase::Linear, project.tempo, project.sampleRate).value +
					delay;
				auto finish = part.position;
				finish.value += part.length;
				auto end =
					time::rebase(finish, time::TimeBase::Linear, project.tempo, project.sampleRate).value + delay;
				if (const auto played = ends.find(id); start < 0 && played != ends.end())
					end = std::max(end, played->second);
				for (const size_t i : ranges.at(part.track))
					if (start < render.ends[i] && end > render.starts[i])
					{
						input["parts"].push_back(toJson(part));
						break;
					}
			}
		return input;
	}

	void ProjectModel::checkRenderMove(ObjectId track) const
	{
		for (const auto& [token, render] : m_trackRenders)
			for (const ObjectId id : render->lockedTracks)
			{
				ObjectId parent = id;
				while (parent != 0)
				{
					if (parent == track)
						throw CommandError("the track is being rendered");
					parent = m_project.trackById.at(parent).parent;
				}
			}
	}

	bool ProjectModel::affectsRender(const ProjectChange& change, const TrackRender& render)
	{
		if (change.settingsBefore && change.settingsAfter)
		{
			const auto& before = *change.settingsBefore;
			const auto& after = *change.settingsAfter;
			if (std::tie(before.sampleRate, before.tempo, before.panLaw, before.rootKey, before.transpose,
					before.autoFades, before.busses) !=
				std::tie(after.sampleRate, after.tempo, after.panLaw, after.rootKey, after.transpose, after.autoFades,
					after.busses))
				return true;
		}
		const auto known = [&render](const auto& changes)
		{
			return std::any_of(changes.begin(), changes.end(),
				[&render](const auto& object) { return render.inputObjects.count(object.id) != 0; });
		};
		if (known(change.tracks) || known(change.channels) || known(change.slots) || known(change.audioEvents) ||
			known(change.audioParts) || known(change.midiParts) || known(change.automation) || known(change.clips) ||
			known(change.media) || known(change.drumMaps) || known(change.articulationMaps) || known(change.patterns))
			return true;
		// New objects are not in the starting input. Check their owners on either side, including rerouting a MIDI
		// track into the rendered instrument. An event outside the range can still pass the detailed comparison.
		const auto onTrack = [&render](const auto& changes)
		{
			for (const auto& change : changes)
				for (const auto* value : {&change.before, &change.after})
					if (*value && render.inputObjects.count((*value)->track) != 0)
						return true;
			return false;
		};
		if (onTrack(change.audioEvents) || onTrack(change.audioParts) || onTrack(change.midiParts) ||
			onTrack(change.automation))
			return true;
		// The same through the MIDI device of a rendered external instrument (playThroughInstruments). Any instrument's
		// port counts, as the detailed comparison tells which ones the render plays.
		const auto hardware = [&render](const std::string& port)
		{
			return !port.empty() &&
				std::any_of(render.ports.instruments.begin(), render.ports.instruments.end(),
					[&port](const auto& instrument) { return instrument.second == port; });
		};
		const auto onDevice = [&render, &hardware](const std::string& device)
		{
			const auto port = render.ports.devices.find(device);
			return port != render.ports.devices.end() && hardware(port->second);
		};
		// A map's sounds and the map of a track can lead a track's notes there as well.
		if (!change.drumMaps.empty() ||
			std::any_of(change.tracks.begin(), change.tracks.end(), [](const auto& track)
				{ return track.before && track.after && track.before->drumMap != track.after->drumMap; }))
			return true;
		for (const auto& slot : change.slots)
			for (const auto* value : {&slot.before, &slot.after})
				if (*value && render.inputObjects.count((*value)->channel) != 0)
					return true;
		for (const auto& channel : change.channels)
			for (const auto* value : {&channel.before, &channel.after})
				if (*value)
				{
					if (render.inputObjects.count((*value)->track) != 0 ||
						render.inputObjects.count((*value)->output) != 0 ||
						render.inputObjects.count((*value)->instrumentOutput.channel) != 0 ||
						hardware((*value)->midiPort) || onDevice((*value)->device))
						return true;
					for (const auto& send : (*value)->midiSends.slots)
						if (render.inputObjects.count(send.output) != 0 || hardware(send.port))
							return true;
				}
		return false;
	}

	std::string ProjectModel::renderAction(uint64_t token) const
	{
		return m_trackRenders.at(token)->freeze ? "Freeze" : "Render in place";
	}

	void ProjectModel::checkRenderLocks(const Project& project, const std::vector<const ProjectChange*>& changes) const
	{
		for (const auto& [token, render] : m_trackRenders)
			if (token != m_applyingRender &&
				std::any_of(changes.begin(), changes.end(),
					[render = render.get()](const auto* change) { return affectsRender(*change, *render); }) &&
				renderInput(project, *render) != render->input)
				throw CommandError("the affected track or range is being rendered");
	}

	void ProjectModel::endTrackRender(uint64_t token, CommandContext& context)
	{
		const auto found = m_trackRenders.find(token);
		if (found == m_trackRenders.end())
			return;
		context.emit("track.renderingChanged",
			{{"tracks", found->second->lockedTracks}, {"job", found->second->job}, {"rendering", false}});
		m_trackRenders.erase(found);
	}

	Json ProjectModel::startTrackRender(
		Engine& engine, const std::shared_ptr<TrackRender>& render, CommandContext& context)
	{
		for (const auto& [token, pending] : m_trackRenders)
			for (const ObjectId id : render->tracks)
				require(std::find(pending->tracks.begin(), pending->tracks.end(), id) == pending->tracks.end(),
					"the track is being rendered");
		const uint64_t token = ++m_nextRender;
		render->input = renderInput(m_project, *render);
		for (const auto& value : render->input)
			if (value.is_array())
				for (const auto& object : value)
					if (object.is_object() && object.contains("id"))
						render->inputObjects.insert(object.at("id").get<ObjectId>());
		for (const auto& track : render->input.at("tracks"))
			render->lockedTracks.push_back(track.at("id").get<ObjectId>());
		m_trackRenders[token] = render;
		Json started;
		try
		{
			started = engine.startJob(render->freeze ? "track.freeze" : "track.renderInPlace",
				[render, token](JobContext& job)
				{
					// The work owns sample leases: release them on this thread before engine shutdown destroys
					// the audio engine, even when the stopped command thread cannot remove the pending render.
					const std::vector<Jobs::Work> work = std::move(render->work);
					std::vector<std::string> written;
					try
					{
						for (size_t i = 0; i < work.size(); ++i)
						{
							job.checkCancelled();
							StepProgress progress(job, i, work.size());
							Json result = work[i](progress);
							for (Json& file : result.at("files"))
							{
								written.push_back(file.at("path").get<std::string>());
								render->files.push_back(std::move(file));
							}
						}
						job.checkCancelled();
						if (!render->mixdown.empty())
						{
							const std::vector<std::string> parts = written;
							const fs::path path =
								createFreeFile(render->mixdown.parent_path(), render->mixdown.filename());
							written.push_back(path.u8string());
							Json mixed = mixFiles(parts, path, render->sampleFormat, render->sampleRate);
							mixed["format"] = render->files.front().at("format"); // every part's
							removeFiles(parts);
							written = {path.u8string()};
							render->files = {std::move(mixed)};
						}
						render->ready.store(true, std::memory_order_release);
						return job.command("track.finishRender", {{"token", token}});
					}
					catch (...)
					{
						removeFiles(written);
						try
						{
							job.command("track.endRender", {{"token", token}});
						}
						catch (...)
						{
							if (!job.cancelled())
								throw; // shutdown can leave no command thread to unlock
						}
						if (job.cancelled())
							throw JobCancelled();
						throw;
					}
				});
			render->job = started.at("job").at("id").get<uint64_t>();
			if (context.call("job.get", {{"job", render->job}}).at("job").at("state") != "running")
			{
				m_trackRenders.erase(token); // starting the job thread failed
				return started;
			}
		}
		catch (...)
		{
			m_trackRenders.erase(token);
			throw;
		}
		context.emit(
			"track.renderingChanged", {{"tracks", render->lockedTracks}, {"job", render->job}, {"rendering", true}});
		return started;
	}

	ProjectModel::~ProjectModel()
	{
		try
		{
			deleteUnfrozenFiles(true);
			restoreFileNames();
		}
		catch (...) // NOLINT(bugprone-empty-catch): out of memory on shutdown leaves the files, nothing more
		{
		}
	}

	void ProjectModel::deleteUnfrozenFiles(bool closing, const Project* opening)
	{
		const auto frozenWith = [](const std::optional<Track>& track, const std::string& path)
		{ return track && track->frozen && track->frozen->path == path; };
		const std::vector<HistoryStep>& steps = m_history.steps();
		std::vector<UnfrozenFile> pending;
		std::vector<fs::path> unused;
		for (UnfrozenFile& file : m_unfrozenFiles)
		{
			// Its step can still be undone or redone: the file waits for it.
			if (!closing &&
				(file.step == 0 ||
					std::any_of(
						steps.begin(), steps.end(), [&file](const HistoryStep& step) { return step.id == file.step; })))
			{
				pending.push_back(std::move(file));
				continue;
			}
			// A closing project may still play it on another track, a duplicate, and the one opened next, which a
			// revert opens with the same extracted file.
			const auto plays = [&file](const Project& project)
			{
				return std::any_of(project.trackById.begin(), project.trackById.end(), [&file](const auto& track)
					{ return track.second.frozen && track.second.frozen->path == file.path; });
			};
			bool used = plays(m_project) || (opening != nullptr && plays(*opening));
			if (!closing)
				for (const HistoryStep& step : steps)
					for (const ObjectChange<Track>& change : step.change.tracks)
						used = used || frozenWith(change.before, file.path) || frozenWith(change.after, file.path);
			if (file.done && !used)
				unused.push_back(fs::u8path(file.path));
		}
		m_unfrozenFiles = std::move(pending);
		if (unused.empty())
			return;
		// The project's file as last saved, another version of it or an auto save may still refer to them, and so may
		// the project files next to the folder a file is in, of a project that was then saved in another folder.
		std::set<fs::path> folders;
		if (!projectFolder().empty())
			folders.insert(projectFolder());
		for (const fs::path& file : unused)
		{
			fs::path folder = file.parent_path().parent_path(); // of Freeze, or of freeze in "<name> media"
			const std::string name = folder.filename().u8string();
			const std::string extracted = " media";
			if (name.size() > extracted.size() &&
				name.compare(name.size() - extracted.size(), extracted.size(), extracted) == 0)
				folder = folder.parent_path();
			folders.insert(std::move(folder));
		}
		std::set<files::FileIdentity> referred;
		try
		{
			std::set<fs::path> projectFiles;
			for (const fs::path& folder : folders)
				for (fs::path& file : projectFilesIn(folder))
					projectFiles.insert(std::move(file));
			std::error_code error;
			if (const fs::path file = fs::u8path(m_file); !m_file.empty() && (fs::exists(file, error) || error))
				projectFiles.insert(file); // whatever its extension is
			referred = filesReferredBy({projectFiles.begin(), projectFiles.end()});
		}
		catch (const CommandError& error)
		{
			logging::warning("The freeze files of unfrozen tracks stay: {}", error.what());
			return;
		}
		std::error_code error;
		for (const fs::path& file : unused)
			if (const auto identity = files::fileIdentity(file); identity && referred.count(*identity) == 0)
				fs::remove(file, error); // a file that is held open stays
	}

	void ProjectModel::tieUnfrozenFiles(uint64_t step)
	{
		if (step == 0)
			m_unfrozenFiles.erase(std::remove_if(m_unfrozenFiles.begin(), m_unfrozenFiles.end(),
									  [](const UnfrozenFile& file) { return file.step == 0; }),
				m_unfrozenFiles.end());
		for (UnfrozenFile& file : m_unfrozenFiles)
			if (file.step == 0)
				file.step = step;
	}

	void ProjectModel::registerRenderCommands(Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		const Json tail = {{"type", "number"}, {"minimum", 0}, {"maximum", 60}};
		// Freeze files go into the Freeze folder in the project's folder (reference manual p. 220), or for a project
		// without a file into the folder its recordings go to; without that folder there is none (#2001).
		const auto freezeFolder = [this]
		{
			const fs::path folder = projectFolder().empty() ? unsavedMediaFolder(m_settingsDirectory) : projectFolder();
			require(!folder.empty(), "there is no folder for the freeze files: save the project first");
			return folder / "Freeze";
		};

		engine.registerCommand(
			{"track.freeze", 2,
				"Freezes audio tracks, instrument tracks and standalone rack returns (reference manual pp. 219-220, "
				"991-993): renders what each plays after its "
				"pre-fader plugin slots, before the strip's other sections (the instrument, the events, the pre "
				"section and the inserts, and with strip.preInserts and a pre-fader slot the strip's modules, which "
				"are before "
				"those then: frozen.strip), offline from the project's start to the end of its last event or note, "
				"with up to tail "
				"seconds more (0 to 60, default 30) that end after the last sample a 24-bit file doesn't hold as "
				"silence, into a 32-bit float WAV file named after the track in the Freeze folder of the project's "
				"folder (for a project without a file, of the folder its recordings go to, and refused without that "
				"folder). The track then plays the "
				"file from the project's start instead of its events, parts, instrument, pre section and pre-fader "
				"slots, which stay as they are; the strip's other sections that the file doesn't hold, the fader, pan, "
				"mute and sends still play, "
				"with their automation, and so do its post-fader slots after the fader. Its monitor and record enable "
				"buttons go off, and those of the MIDI tracks that play it, "
				"and can't be turned on while it is frozen (see channel.set). The file skips the latency of the path "
				"it replaces (up to inserts, or the instrument up to source), so the frozen track plays at the same "
				"project positions as the unfrozen one. Renders as mixdown.export does, in real time through external "
				"effects and instruments, and is refused when it is, for "
				"a frozen or disabled track or for one with nothing to play. For a hosted instrument with further "
				"active outputs, the outputs are captured in one pass into one file per return as well as the "
				"instrument's file. Selecting any of these tracks freezes the whole instrument. One undo step. "
				"Notes routed through MIDI outputs and sends count for instrument tracks and rack returns. "
				"includeInserts false (Include Inserts for Instrument Tracks, p. 992; default true) renders a track "
				"instrument or rack return's instrument only, before its pre section and pre-fader slots, which then "
				"still play on the file with their automation (the track's frozen.inserts is false), as do its "
				"post-fader slots; an audio track's file holds its pre-fader slots in any case. Returns a cancellable "
				"background job; its result holds the tracks. Affected tracks are "
				"locked until the job applies the freeze as one undo step, fails or is cancelled.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties", {{"tracks", ids}, {"tail", tail}, {"includeInserts", {{"type", "boolean"}}}}},
					{"required", {"tracks"}}},
				{{"type", "object"}, {"properties", {{"job", Jobs::schema()}}}, {"required", {"job"}}}, false},
			[this, freezeFolder, &engine](CommandContext& context)
			{
				const Project& project = m_project;
				const Json& parameters = context.parameters();
				const auto groups = freezeGroups(project, parameters);
				const double seconds = parameters.value("tail", 30.0);
				const bool inserts = parameters.value("includeInserts", true);
				const WithoutSolo plain = withoutSolo(project, m_snapshots.latest());
				const fs::path folder = freezeFolder();
				auto render = std::make_shared<TrackRender>();
				render->parameters = parameters;
				render->freeze = true;
				render->ports =
					hardwarePorts(engine.setting("audio.externalInstruments"), engine.setting("midi.devices"));
				for (const std::vector<ObjectId>& group : groups)
				{
					const Track& source = project.trackById.at(group.front());
					const RenderedProject played =
						renderedProject(project, m_snapshots.latest(), {source.channel}, render->ports);
					const WithoutSolo& unsoloed = played.own ? *played.own : plain;
					const Span span = spanOf(*unsoloed.snapshot, source.channel);
					Json exports = Json::array();
					std::vector<ObjectId> channels;
					for (const ObjectId id : group)
					{
						const Track& track = project.trackById.at(id);
						require(!track.frozen, track.name + " is frozen already");
						require(track.enabled, track.name + " is disabled");
						render->tracks.push_back(id);
						render->starts.push_back(0);
						render->ends.push_back(span.end);
						channels.push_back(track.channel);
						exports.push_back({{"channel", track.channel}, {"stem", fileNameOf(track)}});
					}
					require(span.start.has_value(), source.name + " has nothing to freeze");
					render->work.push_back(engine.prepareMixdown(
						{{"folder", folder.u8string()}, {"channels", channels}, {"exports", std::move(exports)},
							{"start", 0}, {"end", span.end},
							{"point", inserts || !hostsInstrument(source.type) ? "inserts" : "source"},
							{"tail", seconds}, {"sampleFormat", "float32"}},
						unsoloed.project ? &*unsoloed.project : nullptr));
				}
				return startTrackRender(engine, render, context);
			});
		addEdit(engine,
			{"track.unfreeze", 1,
				"Unfreezes frozen tracks: they play their events, instrument and plugin slots again. Selecting any "
				"output of a frozen instrument unfreezes all of its outputs as one step. Their freeze "
				"files stay, so the step can be undone. deleteFiles true (Delete Freeze Files, reference manual "
				"p. 993; default false) deletes them once the step can't be undone anymore: when it is dropped from "
				"the history or the project is closed with it done, unless a track plays them then. One undo step. "
				"Returns the tracks.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties", {{"tracks", ids}, {"deleteFiles", {{"type", "boolean"}}}}},
					{"required", {"tracks"}}},
				{{"type", "object"}, {"properties", {{"tracks", {{"type", "array"}}}}}, {"required", {"tracks"}}},
				false},
			"Unfreeze",
			[this](Project& project, CommandContext& context)
			{
				const auto groups = freezeGroups(project, context.parameters());
				for (const auto& group : groups)
					for (const ObjectId id : group)
					{
						const Track& track = project.trackById.at(id);
						require(track.frozen.has_value(), track.name + " isn't frozen");
					}
				Json result = Json::array();
				const bool deleteFiles = context.parameters().value("deleteFiles", false);
				for (const auto& group : groups)
					for (const ObjectId id : group)
					{
						Track& track = project.trackById.at(id);
						if (deleteFiles)
							m_unfrozenFiles.push_back({track.frozen->path, 0, true}); // tied to the history step
						track.frozen.reset();
						result.push_back(toJson(track));
						context.emit("track.changed", {{"track", result.back()}});
					}
				return Json{{"tracks", std::move(result)}};
			});
		const Json relinkEntry = {{"type", "object"}, {"additionalProperties", false},
			{"properties", {{"track", integer}, {"from", {{"type", "string"}}}, {"path", {{"type", "string"}}}}},
			{"required", {"track", "from", "path"}}};
		addEdit(engine,
			{"track.relinkFreeze", 1,
				"Points frozen tracks at other freeze files, such as copies that media.prepareArchive made, as one "
				"undo step. An entry applies only if its track is still frozen and plays from, and the new file can "
				"be read and has the freeze file's sample rate, channels and length; otherwise it is skipped, and "
				"with project every entry is skipped unless that project is still open (project.revision's "
				"project). Returns the tracks it relinked and the ones it skipped.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties", {{"files", {{"type", "array"}, {"items", relinkEntry}}}, {"project", integer}}},
					{"required", {"files"}}},
				{{"type", "object"}, {"properties", {{"relinked", ids}, {"skipped", ids}}},
					{"required", {"relinked", "skipped"}}},
				false},
			"Relink freeze files",
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				// Files copied for another project don't belong to this one.
				const bool otherProject =
					parameters.contains("project") && parameters.at("project").get<uint64_t>() != m_openedRevision;
				Json relinked = Json::array();
				Json skipped = Json::array();
				for (const Json& entry : parameters.at("files"))
				{
					const auto id = entry.at("track").get<ObjectId>();
					const std::string path = entry.at("path").get<std::string>();
					require(!path.empty(), "path must not be empty");
					const auto track = project.trackById.find(id);
					const auto fits = [&path](const Freeze& freeze)
					{
						try
						{
							const AudioFileInfo info = AudioFileReader::open(path)->info();
							return info.sampleRate == freeze.sampleRate && info.channels == freeze.channels &&
								info.frames == freeze.length;
						}
						catch (const AudioFileError&)
						{
							return false;
						}
					};
					if (otherProject || track == project.trackById.end() || !track->second.frozen ||
						track->second.frozen->path != entry.at("from").get<std::string>() ||
						!fits(*track->second.frozen))
					{
						skipped.push_back(id);
						continue;
					}
					track->second.frozen->path = path;
					context.emit("track.changed", {{"track", toJson(track->second)}});
					relinked.push_back(id);
				}
				return Json{{"relinked", std::move(relinked)}, {"skipped", std::move(skipped)}};
			});

		const Json processing = {{"type", "string"},
			{"enum", {"dry", "channelSettings", "completeSignalPath", "completeSignalPathMasterFx"}}};
		engine.registerCommand(
			{"track.renderInPlace", 2,
				"Renders audio and instrument tracks in place (reference manual pp. 1471-1477): what each plays from "
				"start to end, in project samples (a range selection; default: from the start of its first event or "
				"note to the end of its last), with up to tail seconds more (0 to 60, default 0) that end after the "
				"last sample a 24-bit file doesn't hold as silence, into a WAV file (sampleFormat as in "
				"mixdown.export, default float32) in the project's media folder (for a project without a file, the "
				"folder its recordings go to, and refused without that folder), named name or after the track, and "
				"puts it as one event at start on a "
				"new audio track below the track, named after it with (Rendered), which plays through the same "
				"output. processing: dry renders what plays on the channel, before its pre section and plugin slots, "
				"and the new track gets the channel's slots and their pre-/post-fader divider, strip, fader, pan and "
				"sends; channelSettings (the "
				"default) renders after the pre-fader slots and the strip, before the fader, and the new track gets "
				"copies of the post-fader slots, the fader, pan and sends; completeSignalPath renders the output bus "
				"that "
				"the track's output ends in, through "
				"groups, as it plays the track alone (soloed), with its groups and effect channels, before the bus's "
				"fader, in the bus's format, and the new track plays into that bus without settings; "
				"completeSignalPathMasterFx renders it after the bus's fader too. sourceTracks: keep (the default), "
				"mute, disable or remove the "
				"tracks rendered; hideSourceTracks true hides them in the project window unless they are removed, as "
				"trackVisibility.set does, which undo leaves; sourceEvents mute (default keep) mutes the events and "
				"parts in events, or without events those the range from start to end reaches into on the tracks: "
				"with the user setting editing.rangeToolSplitsPartlySelectedEvents cut at its edges, only what lies "
				"in it (range.set), else whole (p. 1476). Renders as mixdown.export does, in real time through "
				"external "
				"effects and instruments, and is refused when it is, "
				"for a disabled track, "
				"with dry for a frozen track (its freeze file is already through the slots that dry copies), and "
				"with the complete signal paths for a muted track or one whose output ends in no output bus. The "
				"rendered files skip the latency of their paths up to the render point, so the new track lines up "
				"with the source. One undo "
				"step when the background job finishes. Returns a cancellable job whose result holds the new tracks, "
				"media files and events, in order. mode: oneEvent (default), separateEvents (one file per event or "
				"part), or blockEvents (combine adjacent or overlapping events and parts). Each source gets one "
				"destination track. events optionally limits the input to audio event, audio part and MIDI part ids "
				"on the selected tracks, excluding other material even where it overlaps or plays in the tail. "
				"start/end clips those event ranges. Event selection and separate/block modes require unfrozen "
				"tracks. Affected tracks and rendered events are locked until the job ends. tailBars (Tail Mode in "
				"bars and beats, p. 1473; 0 to 16) gives the tail in bars of the time signature at the range's "
				"end instead of tail. folder (File Path) renders into that folder, an absolute path, instead of the "
				"media folder. mixdown true (Mix down to One Audio File) sums the tracks' renders from the start "
				"of the earliest range to the end of the latest into one file on one new track, named name and "
				"(Rendered), or Mixdown (Rendered), below the first track; it needs several tracks that play "
				"through one output, oneEvent and no dry processing. With channelSettings it renders after the "
				"panners, without the faders and mutes, and the new track gets no settings: centred at 0 dB. It is "
				"refused then for a track with an active plugin in a post-fader slot that isn't bypassed, as one new "
				"track can't take the slots of several. The tracks' panners must put out one format, the file's.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"tracks", ids}, {"events", {{"type", "array"}, {"items", integer}, {"minItems", 1}}},
							{"mode", {{"type", "string"}, {"enum", {"oneEvent", "separateEvents", "blockEvents"}}}},
							{"start", {{"type", "integer"}, {"minimum", 0}}},
							{"end", {{"type", "integer"}, {"minimum", 0}}}, {"processing", processing}, {"tail", tail},
							{"sampleFormat",
								{{"type", "string"}, {"enum", {"int16", "int24", "int32", "float32", "float64"}}}},
							{"sourceTracks", {{"type", "string"}, {"enum", {"keep", "mute", "disable", "remove"}}}},
							{"hideSourceTracks", {{"type", "boolean"}}},
							{"sourceEvents", {{"type", "string"}, {"enum", {"keep", "mute"}}}},
							{"name", {{"type", "string"}, {"minLength", 1}}},
							{"tailBars", {{"type", "number"}, {"minimum", 0}, {"maximum", 16}}},
							{"folder", {{"type", "string"}, {"minLength", 1}}}, {"mixdown", {{"type", "boolean"}}}}},
					{"required", {"tracks"}}},
				{{"type", "object"}, {"properties", {{"job", Jobs::schema()}}}, {"required", {"job"}}}, false},
			[this, &engine](CommandContext& context)
			{
				const Project& project = m_project;
				const Json& parameters = context.parameters();
				const std::vector<ObjectId> tracks = trackList(parameters);
				require(parameters.contains("start") == parameters.contains("end"), "give both start and end, or none");
				require(parameters.value("sourceEvents", std::string("keep")) == "keep" ||
						parameters.contains("events") || parameters.contains("start"),
					"sourceEvents mute needs events or a range, the events and parts to mute");
				if (parameters.contains("start"))
					require(parameters.at("end").get<time::Samples>() > parameters.at("start").get<time::Samples>(),
						"the range is empty: end must be after start");
				require(!parameters.contains("tail") || !parameters.contains("tailBars"),
					"give tail or tailBars, not both");
				require(!parameters.contains("folder") ||
						fs::u8path(parameters.at("folder").get<std::string>()).is_absolute(),
					"folder must be an absolute path");
				const bool mixdown = parameters.value("mixdown", false);
				if (mixdown)
				{
					require(tracks.size() > 1, "mixdown needs several tracks");
					require(parameters.value("processing", std::string()) != "dry",
						"mixdown renders the tracks' settings: it can't be dry");
					require(parameters.value("mode", std::string("oneEvent")) == "oneEvent",
						"mixdown makes one event: mode must be oneEvent");
					const auto output = [&project](ObjectId id)
					{
						const auto track = project.trackById.find(id);
						return track == project.trackById.end() ? ObjectId{0}
																: project.channels.at(track->second.channel).output;
					};
					for (const ObjectId id : tracks)
						require(
							output(id) == output(tracks.front()), "mixdown needs tracks that play through one output");
					// After the panners each file has the format its panner puts out, which the files must share to
					// sum: a stereo track keeps two channels on a mono output, where a mono track has one. Complete
					// signal paths end in one bus.
					const std::vector<RenderChannel>& channels = m_snapshots.latest().channels;
					const auto format = [&channels](ObjectId id)
					{
						const auto channel = std::find_if(channels.begin(), channels.end(),
							[id](const RenderChannel& candidate) { return candidate.track == id; });
						if (channel == channels.end())
							return ChannelFormat::None;
						return channelOutputFormat(*channel);
					};
					for (const ObjectId id : tracks)
						require(completePath(parameters) || format(id) == format(tracks.front()),
							"mixdown needs tracks whose panners put out one format");
				}
				if (parameters.contains("events"))
				{
					require(!parameters.at("events").empty(), "events must not be empty");
					std::set<ObjectId> selected;
					for (const auto& value : parameters.at("events"))
					{
						const ObjectId id = value.get<ObjectId>();
						require(selected.insert(id).second, "events names an event twice");
						ObjectId owner = 0;
						const auto find = [&](const auto& collection)
						{
							const auto found = collection.find(id);
							if (found != collection.end())
								owner = found->second.track;
						};
						find(project.audioEvents);
						find(project.audioParts);
						find(project.midiParts);
						require(owner != 0, "there is no audio event or part " + std::to_string(id));
						require(std::find(tracks.begin(), tracks.end(), owner) != tracks.end(),
							"events must belong to the selected tracks");
					}
				}
				const bool split =
					parameters.contains("events") || parameters.value("mode", std::string("oneEvent")) != "oneEvent";
				const std::string mode = parameters.value("processing", std::string("channelSettings"));
				const bool complete = completePath(parameters);
				const char* point = "output";
				if (mode == "dry")
					point = "source";
				else if (mode == "channelSettings")
					point = mixdown ? "panner" : "strip"; // one new track can't take several panners (pp. 279-280)
				const WithoutSolo plain = withoutSolo(project, m_snapshots.latest());
				const HardwarePorts ports =
					hardwarePorts(engine.setting("audio.externalInstruments"), engine.setting("midi.devices"));
				std::vector<RenderedProject> played; // by track
				std::vector<std::vector<EventRender>> groups;
				std::map<time::Samples, std::vector<ObjectId>> delays;
				for (const ObjectId id : tracks)
				{
					const Track& track = renderable(project, id);
					require(track.enabled, track.name + " is disabled");
					// Not only once it has rendered: the job's end mutes the source's events or removes the track.
					require(!track.lock ||
							(parameters.value("sourceEvents", std::string("keep")) == "keep" &&
								parameters.value("sourceTracks", std::string("keep")) != "remove"),
						track.name + " is locked: unlock it to mute its events or remove it");
					// A freeze file is already through the pre section and the slots that dry copies onto the new
					// track.
					require(mode != "dry" || !track.frozen, track.name + " is frozen: unfreeze it to render it dry");
					require(!split || !track.frozen, track.name + " is frozen: unfreeze it to render events or parts");
					// The file ends before the post-fader slots, and one new track can't take those of several.
					const Channel& channel = project.channels.at(track.channel);
					for (size_t s = channel.preFaderSlots; mixdown && !complete && s < channel.slots.size(); ++s)
					{
						const Slot& slot = project.slots.at(channel.slots[s]);
						require(slot.bypass || !slot.active,
							track.name + " has " + slot.name +
								" in a post-fader slot, which a mixdown with channel settings leaves out: bypass it, "
								"move it before the fader or render the complete signal path");
					}
					played.push_back(renderedProject(project, m_snapshots.latest(), {track.channel}, ports));
					const RenderSnapshot& snapshot = played.back().own ? *played.back().own->snapshot : *plain.snapshot;
					// The complete signal path goes through the mute; the render solos the track alone, so another
					// track's solo doesn't silence it there.
					const auto render = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
						[&track](const RenderChannel& channel) { return channel.id == track.channel; });
					require(!complete || render == snapshot.channels.end() || !render->muted,
						track.name + " is muted: unmute it to render its complete signal path");
					// From the project, as a frozen track's freeze file has the delay, but its RenderChannel none.
					delays[delaySamples(project, channel)].push_back(id);
					require(!complete || signalPath(project, track.channel).bus != 0,
						track.name + " plays into no output bus: route it to one to render its complete signal path");
					if (split)
					{
						groups.push_back(eventRenders(
							played.back().routed ? *played.back().routed : project, snapshot, track, parameters));
						require(!groups.back().empty(), track.name + " has no events or parts in the render range");
						continue;
					}
					Span span = spanOf(snapshot, track.channel);
					if (parameters.contains("start"))
						span = {parameters.at("start").get<time::Samples>(), parameters.at("end").get<time::Samples>()};
					require(span.start.has_value(), track.name + " has nothing to render");
					require(span.end > *span.start, "the range is empty: end must be after start");
					groups.push_back({{*span.start, span.end, {}}});
				}
				fs::path folder;
				if (parameters.contains("folder"))
					folder = fs::u8path(parameters.at("folder").get<std::string>());
				else
					folder = writeFolder();
				require(!folder.empty(), "there is no folder to render into: save the project first");
				auto render = std::make_shared<TrackRender>();
				render->parameters = parameters;
				render->ports = ports;
				render->delays = std::move(delays);
				render->splitSourceEvents = !parameters.contains("events") &&
					parameters.value("sourceEvents", std::string("keep")) == "mute" &&
					context.call("settings.get", {{"key", "editing.rangeToolSplitsPartlySelectedEvents"}})
						.at("value")
						.get<bool>();
				if (mixdown)
				{
					// Every track from one start to one end, so that their files add up sample by sample.
					time::Samples start = groups.front().front().start;
					time::Samples end = groups.front().front().end;
					for (const auto& track : groups)
					{
						start = std::min(start, track.front().start);
						end = std::max(end, track.front().end);
					}
					for (auto& track : groups)
						track.front() = {start, end, track.front().events};
					// A file in folder, whatever the name has in it: "AC/DC" is no subfolder, "../Mix" no path out of
					// it.
					render->mixdown =
						folder / fs::u8path(safeFileName(parameters.value("name", std::string("Mixdown"))) + ".wav");
					render->sampleFormat = parameters.value("sampleFormat", std::string("float32"));
					render->sampleRate = project.sampleRate;
				}
				// The complete signal path renders the output bus with the track soloed alone, so that its groups and
				// effect channels play only what it plays into them; without + Master FX at 0 dB and without its
				// sections and inserts, before the bus's settings (pp. 1472-1473).
				for (size_t i = 0; i < tracks.size(); ++i)
				{
					const Track& track = project.trackById.at(tracks[i]);
					const Project& routed = played[i].routed ? *played[i].routed : project;
					const WithoutSolo& unsoloed = played[i].own ? *played[i].own : plain;
					std::optional<Project> alone;
					Json left;
					if (complete)
					{
						alone = completeSignalPath(unsoloed.project ? *unsoloed.project : routed, track.channel,
							mode == "completeSignalPathMasterFx");
						left = leftOutTracks(routed, track.channel);
					}
					else if (split) // the notes that restart its modulators, whatever parts are selected
					{
						left["noteTracks"] = leftOutTracks(routed, track.channel).at("noteTracks");
					}
					for (const auto& group : groups[i])
					{
						render->tracks.push_back(track.id);
						render->starts.push_back(group.start);
						render->ends.push_back(group.end);
						Json request = {{"folder", folder.u8string()},
							{"name", mixdown ? fileNameOf(track) : parameters.value("name", fileNameOf(track))},
							{"channels", {complete ? signalPath(project, track.channel).bus : track.channel}},
							{"start", group.start}, {"end", group.end}, {"point", point},
							{"tail", tailAfter(project, parameters, group.end)},
							{"sampleFormat",
								mixdown ? std::string("float32")
										: parameters.value("sampleFormat", std::string("float32"))}};
						if (split)
						{
							request["renderEvents"] = group.events;
							request["keyTracks"] = keyTracks(routed, *unsoloed.snapshot, track.channel);
						}
						if (!left.is_null())
							request.update(left);
						const std::optional<Project>& rendered = complete ? alone : unsoloed.project;
						render->work.push_back(engine.prepareMixdown(request, rendered ? &*rendered : nullptr));
					}
				}
				// The new tracks' plugins are as they are now, not when the render is done.
				if (!complete && !mixdown)
				{
					std::vector<ObjectId> slots;
					for (const ObjectId id : tracks)
					{
						const Channel& channel = project.channels.at(project.trackById.at(id).channel);
						const size_t first = firstCopiedSlot(channel, mode);
						slots.insert(slots.end(), channel.slots.begin() + static_cast<std::ptrdiff_t>(first),
							channel.slots.end());
					}
					render->states = liveStates(slots);
				}
				return startTrackRender(engine, render, context);
			});

		const Json tokenSchema = {{"type", "object"}, {"properties", {{"token", integer}}}, {"required", {"token"}},
			{"additionalProperties", false}};
		engine.registerCommand(
			{"track.endRender", 1, "Releases a background render's track locks after failure or cancellation.",
				tokenSchema, {{"type", "object"}}, false},
			[this](CommandContext& context)
			{
				require(context.internal(), "only a render job can release its tracks");
				endTrackRender(context.parameters().at("token").get<uint64_t>(), context);
				return Json::object();
			});
		engine.registerCommand({"track.renderLocks", 1, "The tracks locked by background rendering, with each job id.",
								   CommandInfo{}.parameters,
								   Json::parse(R"({"type":"object","properties":{"locks":{"type":"array","items":{
					"type":"object","properties":{"tracks":{"type":"array","items":{"type":"integer"}},
					"job":{"type":"integer"}},"required":["tracks","job"]}}},"required":["locks"]})"),
								   true},
			[this](CommandContext&)
			{
				Json locks = Json::array();
				for (const auto& [token, render] : m_trackRenders)
					locks.push_back({{"tracks", render->lockedTracks}, {"job", render->job}});
				return Json{{"locks", std::move(locks)}};
			});
		// The completion is an ordinary document edit: rollback, events and undo stay on the command thread.
		addEdit(engine,
			{"track.finishRender", 1,
				"Applies a prepared background track render as one undo step; only its engine job may call it.",
				tokenSchema,
				{{"type", "object"}, {"properties", {{"tracks", {{"type", "array"}}}, {"media", ids}, {"events", ids}}},
					{"required", {"tracks"}}},
				false},
			"Render tracks",
			[this, &engine](Project& project, CommandContext& context)
			{
				require(context.internal(), "only a render job can apply its result");
				const uint64_t token = context.parameters().at("token").get<uint64_t>();
				const auto found = m_trackRenders.find(token);
				require(found != m_trackRenders.end(), "there is no pending track render");
				const auto render = found->second;
				require(render->ready.load(std::memory_order_acquire), "the render is not ready");
				const Json& parameters = render->parameters;
				const auto& tracks = render->tracks;
				const auto& files = render->files;
				// job.cancel and completion are ordered by the command thread.
				require(!engine.jobCancelled(render->job), "render cancelled");
				if (render->freeze)
				{
					require(files.size() == tracks.size(), "freeze did not render a file for every track");
					Json result = Json::array();
					for (size_t i = 0; i < tracks.size(); ++i)
					{
						Track& track = project.trackById.at(tracks[i]);
						const Channel& channel = project.channels.at(track.channel);
						track.frozen = Freeze{files[i].at("path").get<std::string>(), project.sampleRate,
							channelCount(channel.format), files[i].at("frames").get<time::Samples>(),
							!hostsInstrument(track.type) || parameters.value("includeInserts", true)};
						// Without a pre-fader slot the channel's own node plays the modules (stripBeforeInserts), after
						// the point that the file is taken from.
						track.frozen->strip = track.frozen->inserts && channel.sections.stripPreInserts &&
							!channel.slots.empty() && channel.preFaderSlots > 0;
						result.push_back(toJson(track));
						context.emit("track.changed", {{"track", result.back()}});
					}
					// The buttons the freezes lock (lockedByFreeze) go off.
					for (auto& [id, channel] : project.channels)
						if ((channel.monitor || channel.recordEnable) && lockedByFreeze(project, channel))
						{
							channel.monitor = channel.recordEnable = false;
							context.emit("channel.changed", {{"channel", toJson(channel)}});
						}
					return Json{{"tracks", std::move(result)}};
				}
				const std::string mode = parameters.value("processing", std::string("channelSettings"));
				const bool complete = completePath(parameters);
				std::vector<Span> spans;
				std::vector<std::string> written;
				for (size_t i = 0; i < files.size(); ++i)
				{
					spans.push_back({render->starts[i], render->ends[i]});
					written.push_back(files[i].at("path").get<std::string>());
				}
				const auto run = [this, &project, &context](const char* command, const Json& commandParameters)
				{
					CommandContext inner(commandParameters, &context);
					return m_edits.at(command).handler(project, inner);
				};
				Json added = Json::array();
				Json media = Json::array();
				Json events = Json::array();
				std::map<ObjectId, ObjectId> destinations;

				for (size_t i = 0; i < files.size(); ++i)
				{
					const Track& source = project.trackById.at(tracks[i]);
					const Channel from = project.channels.at(source.channel);
					const std::vector<ObjectId>& siblings =
						source.parent == 0 ? project.tracks : project.trackById.at(source.parent).children;
					const Json mediaFile = run("media.add", {{"path", written[i]}}).at("media");
					const std::string name =
						!render->mixdown.empty() ? parameters.value("name", std::string("Mixdown")) : source.name;
					Json trackParameters = {{"type", "audio"}, {"name", name + " (Rendered)"},
						{"timeBase", timeBaseName(source.timeBase)}, {"parent", source.parent},
						{"index",
							std::distance(siblings.begin(), std::find(siblings.begin(), siblings.end(), source.id)) +
								1}};
					// The bus's or, of a mixdown, the panners' format, by name: several have as many channels.
					if (complete || !render->mixdown.empty())
						trackParameters["format"] = files[i].at("format");
					else
						trackParameters["format"] = formatName(from.format);
					// A complete signal path holds the groups and effect channels: it plays into the bus after them.
					const ObjectId output = complete ? signalPath(project, from.id).bus : from.output;
					if (output != 0)
					{
						trackParameters["output"] = output;
						if (const uint32_t input = from.directRouting.sideChainInputs[0];
							input != 0 && output == from.output)
							trackParameters["outputSideChainInput"] = input;
					}
					const bool first = destinations.count(source.id) == 0;
					if (first)
					{
						destinations[source.id] =
							run("track.add", trackParameters).at("track").at("id").get<ObjectId>();
						added.push_back(destinations.at(source.id));
					}
					const ObjectId track = destinations.at(source.id);
					const auto clip =
						run("clip.add", {{"media", mediaFile.at("id")}}).at("clip").at("id").get<ObjectId>();
					const time::Position at = time::rebase({time::TimeBase::Linear, *spans[i].start},
						project.trackById.at(track).timeBase, project.tempo, project.sampleRate);
					const Json event = run("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", at.value}})
										   .at("event")
										   .at("id");
					// The render holds the global transposition: as recorded events (#1368, reference manual
					// p. 420), it follows the project root key, or with transpose events is independent of it.
					const bool transposed = !project.transpose.events.empty();
					if (transposed || project.rootKey >= 0)
						run("audioEvent.set",
							{{"event", event}, {"rootKey", transposed ? std::string() : rootKeyName(project.rootKey)},
								{"globalTranspose", transposed ? "independent" : "follow"}});
					events.push_back(event);
					media.push_back(mediaFile.at("id"));
					if (!first)
						continue;

					// The settings that weren't rendered; a mixdown's new track stays centred at 0 dB.
					Channel& channel = project.channels.at(project.trackById.at(track).channel);
					if (!complete && render->mixdown.empty())
					{
						channel.sends = from.sends;
						channel.volume = from.volume;
						channel.pan = from.pan;
						channel.panner = from.panner;
						channel.channelPanner = from.channelPanner; // part of the pan, as the converter's settings are
						channel.panLeft = from.panLeft;
						channel.panRight = from.panRight;
						channel.panBypass = from.panBypass;
						channel.sections.surround = from.sections.surround;
						channel.sections.speakers = from.sections.speakers;
						channel.sections.converter = from.sections.converter;
					}
					std::vector<ObjectId> slots;
					const bool dry = mode == "dry";
					if (dry)
					{
						const SurroundPan surround = channel.sections.surround;
						const SpeakerStates speakers = channel.sections.speakers;
						const FormatConverter converter = channel.sections.converter;
						channel.sections = from.sections;
						channel.sections.surround = surround; // as the pan above
						channel.sections.speakers = speakers;
						channel.sections.converter = converter;
					}
					const size_t firstSlot = firstCopiedSlot(from, mode);
					if (!complete && render->mixdown.empty() && (dry || firstSlot < from.slots.size()))
					{
						channel.preFaderSlots = dry ? from.preFaderSlots : 0;
						const std::vector<ObjectId> copied(
							from.slots.begin() + static_cast<std::ptrdiff_t>(firstSlot), from.slots.end());
						for (const ObjectId id : copied)
						{
							Slot slot = liveSlot(project, render->states, id);
							slot.id = project.newId();
							slot.channel = channel.id;
							// The copied slot's split output stays off: it was routed to another channel (#638), and
							// its side-chain connections are lost (#74).
							slot.splitLeft = 0;
							slot.splitRight = 0;
							slot.clearSideChain();
							channel.slots.push_back(slot.id);
							slots.push_back(slot.id);
							project.slots[slot.id] = std::move(slot);
						}
					}
					context.emit("channel.changed", {{"channel", toJson(channel)}});
					for (const ObjectId slot : slots)
						context.emit("plugin.added", {{"slot", describeSlot(project, slot)}});
				}

				if (!render->mixdown.empty()) // the source options apply to every track mixed down
					for (const ObjectId id : tracks)
						destinations.emplace(id, destinations.begin()->second);
				// The source options (reference manual pp. 1473, 1476), the events before their tracks can go.
				if (parameters.value("sourceEvents", std::string("keep")) == "mute" && parameters.contains("events"))
					run("event.set", {{"events", parameters.at("events")}, {"mute", true}});
				else if (parameters.value("sourceEvents", std::string("keep")) == "mute")
					for (const auto& [delay, delayed] : render->delays)
					{
						// Where the events lie that play in the range: one from the project's start on has those too
						// that a negative delay holds there.
						const auto from = parameters.at("start").get<time::Samples>();
						const time::Samples start = from == 0 ? 0 : std::max<time::Samples>(from - delay, 0);
						const time::Samples end = parameters.at("end").get<time::Samples>() - delay;
						if (end > start)
							run("range.set",
								{{"start", start}, {"end", end}, {"tracks", delayed}, {"mute", true},
									{"whole", !render->splitSourceEvents}});
					}
				const std::string sources = parameters.value("sourceTracks", std::string("keep"));
				if (parameters.value("hideSourceTracks", false) && sources != "remove")
				{
					// The stored list keeps removed hidden tracks for undo; trackVisibility.set refuses them.
					std::vector<ObjectId> hidden;
					for (const ObjectId id : project.trackVisibility.hidden)
						if (project.trackById.count(id) != 0)
							hidden.push_back(id);
					for (const auto& [id, destination] : destinations)
						hidden.push_back(id);
					run("trackVisibility.set", {{"hidden", hidden}});
				}
				for (const auto& [id, destination] : destinations)
				{
					if (sources == "mute")
						run("channel.set", {{"channel", project.trackById.at(id).channel}, {"mute", true}});
					else if (sources == "disable")
						run("track.set", {{"track", id}, {"enabled", false}});
					else if (sources == "remove")
						run("track.remove", {{"track", id}});
				}
				return Json{{"tracks", std::move(added)}, {"media", std::move(media)}, {"events", std::move(events)}};
			});
	}
}
