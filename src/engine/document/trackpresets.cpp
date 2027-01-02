// SPDX-License-Identifier: GPL-3.0-or-later
// Track presets and track import and export (#164, reference manual pp. 199-206, 238-244): presets keep the sound of
// one or more tracks, track archives keep tracks with their events and automation. Both are DAWproject files of their
// own, so that they use the project file's serialization, and importing copies tracks from such a file, or from any
// project file, into the project.
#include "engine/document/trackpresets.h"

#include "engine/audiofile/file.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/automationtrim.h"
#include "engine/document/channelsettings.h"
#include "engine/document/document.h"
#include "engine/document/drumtrack.h"
#include "engine/document/layered.h"
#include "engine/document/modulators.h"
#include "engine/document/projectmodel.h"
#include "engine/document/renderinplace.h"
#include "engine/document/samplertrack.h"
#include "engine/document/serialize.h"
#include "engine/document/trackversions.h"
#include "engine/engine.h"
#include "engine/media/backup.h"
#include "engine/midi/articulationmaps.h"
#include "engine/processors/builtin.h"
#include "engine/time/tempomap.h"
#include "engine/time/timecode.h"
#include "platform/files.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iterator>
#include <map>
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
		namespace fs = std::filesystem;

		constexpr const char* g_presets = "Track Presets"; // in the settings folder
		constexpr const char* g_extension = ".dawproject";

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// Check after all routes are mapped, and again after existing tracks are replaced or merged.
		void requireRecordingRoutes(const Project& project)
		{
			for (const auto& [id, channel] : project.channels)
				require(channel.input == 0 || !routingLoops(project, channel.input, id),
					"recording input of channel " + std::to_string(id) + " would make a routing loop");
		}

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		// What a copy of tracks takes along besides the tracks themselves.
		struct CopyOptions
		{
			bool events = true;     // events, parts, markers and track versions
			bool settings = true;   // the channel's settings and inserts
			bool automation = true; // automation lanes
		};

		// The tracks that can be imported and exported. The ones a project has only one of, and VCA faders with their
		// link groups, not yet.
		bool importable(TrackType type)
		{
			return type == TrackType::Audio || type == TrackType::Instrument || type == TrackType::Midi ||
				type == TrackType::Folder || type == TrackType::Group || type == TrackType::Effect ||
				type == TrackType::Marker || type == TrackType::Ruler;
		}

		// The tracks that presets keep the sound of (reference manual p. 238).
		bool presettable(TrackType type)
		{
			return type == TrackType::Audio || type == TrackType::Instrument || type == TrackType::Midi ||
				type == TrackType::Group || type == TrackType::Effect;
		}

		// The version IDs an import gives the file's: a new one for each ID of the file, shared by the versions that
		// shared it there, so that they keep playing together (reference manual p. 233) and none of them falls into a
		// version group the project has of its own.
		class VersionIds
		{
		public:
			explicit VersionIds(const Project& project) : m_next(newVersionId(project)) {}

			int of(int id)
			{
				if (const auto found = m_ids.find(id); found != m_ids.end())
					return found->second;
				return m_ids.emplace(id, m_next++).first->second;
			}

		private:
			std::map<int, int> m_ids;
			int m_next;
		};

		// Copies tracks of one project into another with new ids: their channels, inserts, events, automation, and the
		// clips, media files and drum maps those use; with the events their patterns, which their pattern events play.
		// Routing within the copied tracks stays; routing to busses and channels that weren't copied goes to those of
		// the same name in the project, if it has them (reference manual p. 200). The buttons (mute, solo, listen,
		// monitor, record enable) are off in the copies, and their automation reads, as the reference doesn't import
		// these states. replacedMarkers marker tracks of to are about to be replaced by copies, so these copies don't
		// count towards the limit of marker tracks. versionIds gives the copies' track versions their ids in to;
		// without it they keep the ones they have in from, as an export writes a project of its own.
		class TrackCopier
		{
		public:
			TrackCopier(const Project& from, Project& to, CopyOptions options, std::ptrdiff_t replacedMarkers,
				VersionIds* versionIds)
				: m_from(from), m_to(to), m_options(options), m_firstCopy(to.nextId),
				  m_replacedMarkers(replacedMarkers), m_versionIds(versionIds)
			{
			}

			// Copies a track with the tracks inside it into the folder parent; returns the copy, not yet among the
			// folder's tracks. Tracks inside it that can't be copied stay behind (skipped).
			ObjectId copy(ObjectId id, ObjectId parent)
			{
				Track track = m_from.trackById.at(id);
				if (track.type == TrackType::Marker)
				{
					const auto markerTracks = std::count_if(m_to.trackById.begin(), m_to.trackById.end(),
						[](const auto& entry) { return entry.second.type == TrackType::Marker; });
					require(markerTracks - m_replacedMarkers < g_maxMarkerTracks,
						"a project has at most " + std::to_string(g_maxMarkerTracks) + " marker tracks");
				}
				track.id = m_to.newId();
				track.parent = parent;
				track.children.clear();
				// ponytail: freeze files belong to the other project's media folder; copies come unfrozen.
				track.frozen.reset();
				track.soloLanes.clear(); // off, as the channel's buttons (copyChannel)
				if (track.drumMap != 0)
					track.drumMap = drumMap(track.drumMap);
				if (track.articulationMap != 0)
					track.articulationMap = articulationMap(track.articulationMap);
				if (!m_options.events)
				{
					track.versions.clear();
					track.activeVersion = 1;
				}
				else
				{
					copyPatterns(id, track.id);
					if (m_versionIds != nullptr && hasVersions(track.type))
					{
						track.versions = versionsOf(track);
						for (TrackVersion& version : track.versions)
							version.id = m_versionIds->of(version.id);
						track.activeVersion = m_versionIds->of(track.activeVersion);
					}
				}
				for (TrackVersion& version : track.versions)
				{
					version = copyVersion(m_to, version, track.id);
					// Real copies, as the active version's audio parts (copyEvents) and MIDI parts (copyPart) come in.
					for (AudioPart& part : version.audioParts)
					{
						part.shared = 0;
						part.group = group(part.group);
					}
					for (AudioEvent& event : version.audioEvents)
					{
						event.clip = clip(event.clip);
						event.group = group(event.group);
					}
					for (MidiPart& part : version.midiParts)
						copyPart(part);
				}
				if (track.channel != 0)
					track.channel = copyChannel(track.channel, track.id);
				// The quick controls' plugin targets go to the copied inserts; those of inserts that stayed behind and
				// other tracks' parameters don't come along (reference manual p. 1012).
				for (size_t slot = 0; slot < g_maxQuickControls; ++slot)
				{
					std::optional<AutomationTarget>& control = track.quickControls.at(slot);
					const auto copied = control ? m_slots.find(control->slot) : m_slots.end();
					if (track.quickControlTracks.at(slot) != 0 ||
						(control && control->type == AutomationTargetType::Plugin && copied == m_slots.end()))
						control.reset();
					else if (control && control->type == AutomationTargetType::Plugin)
						control->slot = copied->second;
					track.quickControlTracks.at(slot) = 0;
				}
				m_copies[id] = track.id;
				if (m_options.events)
					copyEvents(id, track.id);
				if (m_options.automation)
					copyAutomation(id, track.id);
				for (const ObjectId child : m_from.trackById.at(id).children)
				{
					if (importable(m_from.trackById.at(child).type))
						track.children.push_back(copy(child, track.id));
					else
						m_skipped.push_back(child);
				}
				const ObjectId result = track.id;
				m_to.trackById[result] = std::move(track);
				return result;
			}

			// Routes the copies once all tracks are copied.
			void connect()
			{
				for (const Bus& bus : m_from.busses)
					if (const auto parent = m_channels.find(bus.parent); parent != m_channels.end())
					{
						Bus child = bus;
						child.id = m_to.newId();
						child.parent = parent->second;
						child.stripSideChain.clear(); // its sources are the other project's channels
						child.volume = std::clamp(child.volume, g_minChannelVolume, m_to.maxVolume);
						m_busses[bus.id] = child.id;
						m_to.busses.push_back(std::move(child));
					}
				for (const auto& [source, copy] : m_channels)
				{
					const Channel& original = m_from.channels.at(source);
					Channel& channel = m_to.channels.at(copy);
					channel.input = bus(original.input, BusDirection::Input);
					if (channel.input == 0)
						channel.input = destination(original.input, false);
					channel.inputChannel = singleInputChannel(m_to, channel);
					channel.output = destination(original.output, false);
					channel.directRouting.sideChainInputs[0] =
						isSideChainDestination(m_to, channel.output, original.directRouting.sideChainInputs[0])
						? original.directRouting.sideChainInputs[0]
						: 0;
					for (ObjectId& direct : channel.directRouting.destinations)
						direct = destination(direct, false);
					for (Send& send : channel.sends)
						send.destination = destination(send.destination, true);
					if (channel.format != ChannelFormat::None)
					{
						// The project's track of that name may host no plugin with a side-chain input (#74).
						dropDestinations(channel,
							[this](ObjectId id, uint32_t input) { return !isOutputDestination(m_to, id, input); });
						if (channel.output == 0 && original.output != 0)
							channel.output = mainMix(m_to);
						if (!isSideChainDestination(m_to, channel.output, channel.directRouting.sideChainInputs[0]))
							channel.directRouting.sideChainInputs[0] = 0;
						while (const std::optional<DirectRoutingRepeat> repeat = directRoutingRepeat(channel))
							channel.directRouting.destinations[repeat->slot - 2] = 0;
						for (size_t slot = 1; slot < g_maxDirectRoutes; ++slot)
							if (channel.directRouting.destinations[slot - 1] == 0)
								channel.directRouting.actives &= static_cast<uint8_t>(~(1u << slot));
						normalizeDirectRouting(channel.directRouting);
					}
					for (midi::EffectSlot& slot : channel.midiSends.slots)
						slot.output = destination(slot.output, true);
				}
				requireRecordingRoutes(m_to);
			}

			// The tracks inside copied folders that stayed behind, from top to bottom.
			const std::vector<ObjectId>& skipped() const { return m_skipped; }

			// The copy of each track copied, by its id in from.
			const std::map<ObjectId, ObjectId>& copies() const { return m_copies; }

			// The copy of each plugin slot copied, by its id in from.
			const std::map<ObjectId, ObjectId>& slots() const { return m_slots; }

			// The media files that were added, not the project's that the copies share.
			const std::vector<ObjectId>& addedMedia() const { return m_addedMedia; }

			// The copy of a clip, with its media file: a file the project has already is used as it is, and so is a
			// clip of the project that is the same but for its id, folder and region ids, so that loading a preset
			// again adds no copies of its clips to the pool. A new one goes into the pool's top folder, or into the
			// folder that folder gives: a drum pad's into Drum Machine (drumPoolFolder, #1614), a sampler's into
			// Sampler Tracks (samplerPoolFolder, #1122).
			ObjectId clip(ObjectId id, ObjectId (*folder)(Project&, CommandContext*) = nullptr)
			{
				if (const auto found = m_clips.find(id); found != m_clips.end())
					return found->second;
				const auto original = m_from.clips.find(id);
				if (original == m_from.clips.end())
					return 0;
				Clip clip = original->second;
				clip.media = media(clip.media);
				if (clip.sourceMedia != 0)
					clip.sourceMedia = media(clip.sourceMedia);
				for (OfflineProcess& process : clip.processes)
				{
					if (process.type != "paste")
						continue;
					Json settings = Json::parse(process.settings, nullptr, false);
					if (settings.is_discarded() || !settings.is_object() || !settings.contains("media"))
						continue;
					const ObjectId pasted = settings.value("media", ObjectId{0});
					if (pasted == 0)
						continue;
					settings["media"] = m_from.media.count(pasted) != 0 ? media(pasted) : ObjectId{0};
					process.settings = settings.dump();
				}
				for (const auto& [mine, other] : m_to.clips)
					if (sameClip(clip, other))
						return m_clips[id] = mine;
				clip.id = m_to.newId();
				clip.folder = folder != nullptr ? folder(m_to, nullptr) : 0;
				for (ClipRegion& region : clip.regions)
					region.id = m_to.newId();
				m_clips[id] = clip.id;
				m_to.clips[clip.id] = std::move(clip);
				return m_clips.at(id);
			}

		private:
			// Compares the media file and name first, which rules out most clips without copying them (#1567).
			static bool sameClip(const Clip& a, const Clip& b)
			{
				if (a.media != b.media || a.name != b.name || a.regions.size() != b.regions.size())
					return false;
				Clip copy = a;
				copy.id = b.id;
				copy.folder = b.folder;
				for (size_t i = 0; i < copy.regions.size(); ++i)
					copy.regions[i].id = b.regions[i].id;
				return copy == b;
			}

			// Whether two files have the same bytes; false if either can't be read. Opened as the readers open files,
			// so that the comparison doesn't lock a file the project plays (#963).
			static bool sameBytes(const std::string& a, const std::string& b)
			{
				std::error_code error;
				const auto size = fs::file_size(fs::u8path(a), error);
				if (error || fs::file_size(fs::u8path(b), error) != size || error)
					return false;
				const detail::File first = detail::openFile(a, "rb");
				const detail::File second = detail::openFile(b, "rb");
				if (!first || !second)
					return false;
				std::vector<char> one(size_t{1} << 16);
				std::vector<char> other(one.size());
				for (;;)
				{
					const size_t read = std::fread(one.data(), 1, one.size(), first.get());
					if (std::fread(other.data(), 1, other.size(), second.get()) != read ||
						!std::equal(one.begin(), one.begin() + static_cast<std::ptrdiff_t>(read), other.begin()))
						return false;
					if (read < one.size())
						return std::ferror(first.get()) == 0 && std::ferror(second.get()) == 0;
				}
			}

			ObjectId copyChannel(ObjectId source, ObjectId track)
			{
				const Channel& original = m_from.channels.at(source);
				Channel channel = original;
				channel.slots.clear();
				if (!m_options.settings)
				{
					channel = Channel();
					channel.format = original.format;
					channel.instrument = original.instrument;
					channel.instrumentParameters = original.instrumentParameters;
					channel.midiInput = original.midiInput;
				}
				// Routed in connect.
				channel.input = original.input;
				channel.inputChannel = original.inputChannel;
				channel.output = original.output;
				channel.directRouting.sideChainInputs[0] = original.directRouting.sideChainInputs[0];
				channel.id = m_to.newId();
				channel.track = track;
				channel.sample = clip(original.sample, samplerPoolFolder); // a sampler's (#180), with the instrument
				channel.pads = original.pads;                              // a drum machine's (#182)
				for (auto& [pad, drum] : channel.pads)
					drum.sample = clip(drum.sample, drumPoolFolder);
				// The fader top may be lower here (as project.set brings volumes down to it).
				channel.volume = std::min(channel.volume, m_to.maxVolume);
				for (Send& send : channel.sends)
					send.level = std::min(send.level, m_to.maxVolume);
				for (CueSend& send : channel.cueSends)
					send.level = std::min(send.level, m_to.maxVolume);
				channel.monitor = false;
				channel.recordEnable = channel.recordFollows = false;
				channel.mute = false;
				channel.solo = false;
				channel.listen = false;
				// The instrument's side-chain connections to the source project's channels stay there (#74), and so
				// does the head-locked signal's source (#190, pp. 861, 865).
				channel.clearInstrumentSideChain();
				channel.decoderSideChain = 0;
				channel.stripSideChain.clear();
				channel.instrumentOutput = {};
				if (m_options.settings)
					for (const ObjectId id : original.slots)
					{
						Slot slot = m_from.slots.at(id);
						slot.id = m_to.newId();
						slot.channel = channel.id;
						// The preset's split output was routed to the source project's channels (#638), and its
						// side-chain connections to its channels (#74).
						slot.splitLeft = 0;
						slot.splitRight = 0;
						slot.clearSideChain();
						m_slots[id] = slot.id;
						channel.slots.push_back(slot.id);
						m_to.slots[slot.id] = std::move(slot);
					}
				m_channels[source] = channel.id;
				m_to.channels[channel.id] = std::move(channel);
				return m_channels.at(source);
			}

			void copyEvents(ObjectId source, ObjectId track)
			{
				std::map<ObjectId, ObjectId> parts;
				for (const auto& [id, original] : m_from.audioParts)
					if (original.track == source)
					{
						AudioPart part = original;
						part.id = m_to.newId();
						part.track = track;
						part.shared = 0;
						part.group = group(part.group);
						parts[id] = part.id;
						m_to.audioParts[part.id] = std::move(part);
					}
				// New ids in stack order keep the order the events are stacked in (#99).
				std::vector<AudioEvent> events;
				for (const auto& [id, event] : m_from.audioEvents)
					if (event.track == source)
						events.push_back(event);
				std::stable_sort(events.begin(), events.end(),
					[](const AudioEvent& a, const AudioEvent& b) { return stackKey(a) < stackKey(b); });
				std::map<ObjectId, ObjectId> ids;
				for (const AudioEvent& event : events)
					ids[event.id] = m_to.newId();
				for (AudioEvent& event : events)
				{
					event.id = ids.at(event.id);
					event.track = track;
					event.front = 0;
					remapCopiedEvent(event, ids);
					const auto part = parts.find(event.part);
					event.part = part == parts.end() ? 0 : part->second;
					event.clip = clip(event.clip);
					event.group = group(event.group);
					m_to.audioEvents[event.id] = event;
				}
				for (const auto& [id, original] : m_from.midiParts)
					if (original.track == source)
					{
						MidiPart part = original;
						part.id = m_to.newId();
						part.track = track;
						copyPart(part);
						m_to.midiParts[part.id] = std::move(part);
					}
				for (const auto& [id, original] : m_from.markers)
					if (original.track == source)
					{
						Marker marker = original;
						marker.id = m_to.newId();
						marker.track = track;
						m_to.markers[marker.id] = std::move(marker);
					}
			}

			void copyAutomation(ObjectId source, ObjectId track)
			{
				for (const auto& [id, original] : m_from.automation)
				{
					if (original.track != source)
						continue;
					AutomationLane lane = original;
					lane.read = true; // as a new lane's: the read state isn't imported (reference manual p. 200)
					if (lane.target.type == AutomationTargetType::Plugin)
					{
						const auto slot = m_slots.find(lane.target.slot);
						if (slot == m_slots.end()) // the plugin stayed behind without the settings
							continue;
						lane.target.slot = slot->second;
					}
					lane.id = m_to.newId();
					lane.track = track;
					std::map<ObjectId, AutomationPoint> points;
					for (const auto& [pointId, point] : lane.points)
					{
						AutomationPoint renumbered = point;
						renumbered.id = m_to.newId();
						if (lane.target.type == AutomationTargetType::Volume ||
							lane.target.type == AutomationTargetType::SendLevel)
							renumbered.value = std::min(renumbered.value, m_to.maxVolume);
						points[renumbered.id] = renumbered;
					}
					lane.points = std::move(points);
					// The trim curve kept apart (#122), its changes limited to the target's range as project.set does.
					const double span = m_to.maxVolume - g_minChannelVolume;
					std::map<ObjectId, AutomationPoint> trim;
					for (const auto& [pointId, point] : lane.trim)
					{
						AutomationPoint renumbered = point;
						renumbered.id = m_to.newId();
						renumbered.value = std::clamp(renumbered.value, -span, span);
						trim[renumbered.id] = renumbered;
					}
					lane.trim = std::move(trim);
					m_to.automation[lane.id] = std::move(lane);
				}
			}

			// The track's patterns with new ids (#1347).
			void copyPatterns(ObjectId source, ObjectId track)
			{
				for (const auto& [id, original] : m_from.patterns)
					if (original.track == source)
					{
						Pattern pattern = original;
						pattern.id = m_to.newId();
						pattern.track = track;
						pattern.copiedFrom = 0;
						m_patterns[id] = pattern.id;
						m_to.patterns[pattern.id] = std::move(pattern);
					}
			}

			// ponytail: shared copies of MIDI parts come as parts of their own; keeping them shared needs their notes'
			// ids mapped alike. A pattern event plays the copy of its pattern; one of a pattern that wasn't copied
			// (another track's) becomes an ordinary part.
			void copyPart(MidiPart& part)
			{
				part.shared = 0;
				part.group = group(part.group);
				const auto pattern = m_patterns.find(part.pattern);
				part.pattern = pattern == m_patterns.end() ? 0 : pattern->second;
				renumber(m_to, part);
			}

			// The copies' own group for a group of the copied events and parts (#2908), on whichever of the tracks.
			ObjectId group(ObjectId id)
			{
				if (id == 0)
					return 0;
				const auto [copy, added] = m_groups.try_emplace(id, 0);
				if (added)
					copy->second = m_to.newId();
				return copy->second;
			}

			ObjectId media(ObjectId id)
			{
				if (const auto found = m_media.find(id); found != m_media.end())
					return found->second;
				MediaFile file = m_from.media.at(id);
				for (const auto& [mine, other] : m_to.media)
					if (other.path == file.path)
						return m_media[id] = mine;
				// The same audio at another path, such as the copy a preset extracted of a file of the project it was
				// saved in, also shares the project's file, which leaves the pool as it was (#1567).
				for (const auto& [mine, other] : m_to.media)
					if (other.length == file.length && other.channels == file.channels &&
						other.sampleRate == file.sampleRate && sameBytes(other.path, file.path))
						return m_media[id] = mine;
				file.id = m_to.newId();
				m_media[id] = file.id;
				m_addedMedia.push_back(file.id);
				m_to.media[file.id] = std::move(file);
				return m_media.at(id);
			}

			// The project's drum map with the same name and sounds, or else a copy.
			ObjectId drumMap(ObjectId id)
			{
				const auto original = m_from.drumMaps.find(id);
				if (original == m_from.drumMaps.end())
					return 0;
				const DrumMap& map = original->second;
				for (const auto& [mine, other] : m_to.drumMaps)
					if (other.name == map.name && other.sounds == map.sounds && other.order == map.order)
						return mine;
				DrumMap copy = map;
				copy.id = m_to.newId();
				const ObjectId result = copy.id;
				m_to.drumMaps[result] = std::move(copy);
				return result;
			}

			// The project's articulation map that is the same but for its id, or else a copy (#175).
			ObjectId articulationMap(ObjectId id)
			{
				const auto original = m_from.articulationMaps.find(id);
				if (original == m_from.articulationMaps.end())
					return 0;
				ArticulationMap copy = original->second;
				for (const auto& [mine, other] : m_to.articulationMaps)
				{
					copy.id = mine;
					if (other == copy)
						return mine;
				}
				copy.id = m_to.newId();
				const ObjectId result = copy.id;
				m_to.articulationMaps[result] = std::move(copy);
				return result;
			}

			// The project's bus with the name of the other project's bus, or 0.
			ObjectId bus(ObjectId id, BusDirection direction) const
			{
				const auto original = std::find_if(
					m_from.busses.begin(), m_from.busses.end(), [id](const Bus& bus) { return bus.id == id; });
				if (original == m_from.busses.end() || original->direction != direction)
					return 0;
				const auto mine = std::find_if(m_to.busses.begin(), m_to.busses.end(),
					[&](const Bus& bus)
					{
						return bus.name == original->name && bus.direction == direction &&
							m_to.channels.count(bus.parent) == 0;
					});
				return mine == m_to.busses.end() ? 0 : mine->id;
			}

			// Where a copy plays or sends to: the copy of a copied channel, the bus of the same name (outputs only), or
			// the channel of the project's track with the same name and type as the destination's track: one it had
			// before the copy, not another copy, which could route the copies in a loop.
			ObjectId destination(ObjectId id, bool send) const
			{
				if (id == 0)
					return 0;
				if (const auto copy = m_channels.find(id); copy != m_channels.end())
					return copy->second;
				if (const auto copy = m_busses.find(id); copy != m_busses.end())
					return copy->second;
				if (const auto copy = m_slots.find(id); copy != m_slots.end())
					return copy->second;
				const auto child = std::find_if(
					m_from.busses.begin(), m_from.busses.end(), [id](const Bus& bus) { return bus.id == id; });
				if (child != m_from.busses.end() && m_from.channels.count(child->parent) != 0)
				{
					const ObjectId parent = destination(child->parent, false);
					const auto mine = std::find_if(m_to.busses.begin(), m_to.busses.end(),
						[&](const Bus& bus)
						{
							return parent != 0 && bus.parent == parent && bus.name == child->name &&
								bus.format == child->format && bus.parentChannels == child->parentChannels;
						});
					return mine != m_to.busses.end() ? mine->id : 0;
				}
				const auto channel = m_from.channels.find(id);
				if (channel == m_from.channels.end())
					return send ? 0 : bus(id, BusDirection::Output);
				const Track& track = m_from.trackById.at(channel->second.track);
				for (const auto& [mine, other] : m_to.trackById)
					if (mine < m_firstCopy && other.name == track.name && other.type == track.type &&
						other.channel != 0)
						return other.channel;
				return 0;
			}

			const Project& m_from;
			Project& m_to;
			CopyOptions m_options;
			ObjectId m_firstCopy; // the copies' ids start here
			std::ptrdiff_t m_replacedMarkers;
			VersionIds* m_versionIds;              // the copies' track version ids, or null to keep the ones of from
			std::map<ObjectId, ObjectId> m_copies; // by the track's id in from
			std::vector<ObjectId> m_skipped;
			std::map<ObjectId, ObjectId> m_channels;
			std::map<ObjectId, ObjectId> m_busses;
			std::map<ObjectId, ObjectId> m_slots;
			std::map<ObjectId, ObjectId> m_clips;
			std::map<ObjectId, ObjectId> m_patterns;
			std::map<ObjectId, ObjectId> m_groups;
			std::map<ObjectId, ObjectId> m_media;
			std::vector<ObjectId> m_addedMedia;
		};

		struct Copied
		{
			std::vector<ObjectId> tracks;        // the copies of the listed tracks that aren't inside a listed folder
			std::vector<ObjectId> skipped;       // the tracks of from inside listed folders that can't be copied
			std::map<ObjectId, ObjectId> copies; // the copy of each track copied, by its id in from
			std::vector<ObjectId> media;         // the media files added
		};

		// Copies tracks of from, each listed once, into the folder parent of to at index, in from's order: a listed
		// folder with the tracks inside it that can be copied, marker tracks at the top level. Listed tracks that can't
		// be copied are refused, also inside a listed folder. Emits nothing: the commands announce what changed.
		// replacedMarkers and versionIds: see TrackCopier.
		Copied copyTracks(const Project& from, Project& to, const std::vector<ObjectId>& tracks, CopyOptions options,
			ObjectId parent, size_t index, std::ptrdiff_t replacedMarkers = 0, VersionIds* versionIds = nullptr)
		{
			require(!tracks.empty(), "no tracks given");
			for (const ObjectId id : tracks)
			{
				const auto track = from.trackById.find(id);
				require(track != from.trackById.end(), "no track " + std::to_string(id));
				require(importable(track->second.type),
					"cannot import or export " + std::string(trackTypeName(track->second.type)) + " tracks yet");
			}
			const auto listed = [&tracks](ObjectId id)
			{ return std::find(tracks.begin(), tracks.end(), id) != tracks.end(); };
			TrackCopier copier(from, to, options, replacedMarkers, versionIds);
			std::vector<ObjectId> copies;
			for (const ObjectId id : from.trackOrder())
			{
				bool inside = false;
				for (ObjectId folder = from.trackById.at(id).parent; folder != 0 && !inside;
					folder = from.trackById.at(folder).parent)
					inside = listed(folder);
				if (!listed(id) || inside)
					continue;
				const bool top = from.trackById.at(id).type == TrackType::Marker;
				const ObjectId copy = copier.copy(id, top ? 0 : parent);
				std::vector<ObjectId>& list = top || parent == 0 ? to.tracks : to.trackById.at(parent).children;
				const size_t at = top ? list.size() : std::min(index++, list.size());
				list.insert(list.begin() + static_cast<std::ptrdiff_t>(at), copy);
				copies.push_back(copy);
			}
			copier.connect();
			const auto copyIn = [](const std::map<ObjectId, ObjectId>& made)
			{
				return [&made](ObjectId id) -> ObjectId
				{
					const auto copy = made.find(id);
					return copy == made.end() ? 0 : copy->second;
				};
			};
			copyLayered(from, to, copyIn(copier.copies()));
			if (options.settings)
				copyModulators(from, to, copyIn(copier.copies()), copyIn(copier.slots()));
			to.instrumentNames.insert(from.instrumentNames.begin(), from.instrumentNames.end());
			if (to.activeMarkerTrack == 0) // as a new marker track is
				for (const ObjectId copy : copies)
					if (to.trackById.at(copy).type == TrackType::Marker)
					{
						to.activeMarkerTrack = copy;
						break;
					}
			return {copies, copier.skipped(), copier.copies(), copier.addedMedia()};
		}

		// The tracks as their ids, names and types, for the tracks an import or export leaves out, from top to bottom.
		Json describe(const Project& project, const std::vector<ObjectId>& tracks)
		{
			Json result = Json::array();
			for (const ObjectId id : project.trackOrder())
				if (std::find(tracks.begin(), tracks.end(), id) != tracks.end())
				{
					const Track& track = project.trackById.at(id);
					result.push_back({{"id", id}, {"name", track.name}, {"type", trackTypeName(track.type)}});
				}
			return result;
		}

		// The sample rates of the media files each track's audio events play, by the track's id, each once from the
		// lowest, also the events of the versions that aren't active, and of its sampler's sample or drum machine's
		// (#180, #182): what Convert Sample Rate has to convert for that track (reference manual p. 205). A media file
		// nothing plays is nobody's.
		std::map<ObjectId, std::set<double>> mediaSampleRatesByTrack(const Project& file)
		{
			std::map<ObjectId, std::set<double>> rates;
			const auto add = [&file, &rates](ObjectId track, ObjectId clipId)
			{
				const auto clip = file.clips.find(clipId);
				if (clip == file.clips.end())
					return;
				const auto media = file.media.find(clip->second.media);
				if (media != file.media.end())
					rates[track].insert(media->second.sampleRate);
			};
			forEveryAudioEvent(file, [&add](const AudioEvent& event) { add(event.track, event.clip); });
			for (const auto& [id, track] : file.trackById)
				if (const auto channel = file.channels.find(track.channel); channel != file.channels.end())
					forEveryInstrumentClip(channel->second, [&add, id = id](ObjectId clip) { add(id, clip); });
			return rates;
		}

		// A file with the given tracks of the project as a project of its own, for track presets and archives: the
		// project's sample rate, tempo, time signatures, fader top and busses, so that the tracks' positions, volumes
		// and routing mean the same there. The tracks inside the folders that can't go along are skipped.
		Project tracksFile(
			const Project& project, const std::vector<ObjectId>& tracks, CopyOptions options, Json* skipped = nullptr)
		{
			Project file;
			file.name = project.name;
			file.sampleRate = project.sampleRate;
			file.tempo = project.tempo;
			file.tempoTrackActive = project.tempoTrackActive;
			file.otherTempo = project.otherTempo;
			file.signatures = project.signatures;
			file.maxVolume = project.maxVolume;
			file.busses = project.busses;
			// Only hardware busses go along without their tracks; connect copies the selected channel parents'
			// children.
			file.busses.erase(std::remove_if(file.busses.begin(), file.busses.end(),
								  [&project](const Bus& bus) { return project.channels.count(bus.parent) != 0; }),
				file.busses.end());
			// The inserts on the output busses (#2911) are no part of the tracks, as the busses' automation isn't.
			for (Bus& bus : file.busses)
			{
				bus.slots.clear();
				bus.preFaderSlots = g_maxSlots;
			}
			file.nextId = project.nextId;
			const Copied copied = copyTracks(project, file, tracks, options, 0, 0);
			if (skipped != nullptr)
				*skipped = describe(project, copied.skipped);
			return file;
		}

		// Returns the media files that are missing, which the file refers to where they were (saveDawProject).
		Json save(const Project& project, const fs::path& file, bool embedMedia)
		{
			try
			{
				if (file.has_parent_path())
					fs::create_directories(file.parent_path());
				DawProjectSaveOptions options;
				options.embedMedia = embedMedia;
				return saveDawProject(project, file.u8string(), options);
			}
			catch (const std::exception& error)
			{
				throw CommandError(error.what());
			}
		}

		// A project or track archive. Media files embedded in it are extracted next to it, as project.load does, unless
		// only what it holds is listed (extract false).
		Project load(const fs::path& file, bool extract = true)
		{
			std::error_code error;
			require(fs::is_regular_file(file, error), "there is no file " + file.u8string());
			try
			{
				return loadDawProject(file.u8string(), extractedMediaFolderFor(file).u8string(), extract);
			}
			catch (const std::exception& problem)
			{
				throw CommandError(problem.what());
			}
		}

		fs::path presetFile(const Engine& engine, const std::string& name)
		{
			require(!engine.settingsDirectory().empty(), "there is no settings folder to keep track presets in");
			return engine.settingsDirectory() / g_presets / fs::u8path(name + g_extension);
		}

		Project loadPreset(const Engine& engine, const std::string& name)
		{
			const std::string problem = pathNameProblem(name);
			require(problem.empty(), problem);
			const fs::path file = presetFile(engine, name);
			std::error_code error;
			require(fs::is_regular_file(file, error), "there is no track preset " + name);
			return load(file);
		}

		// The folder and index below a track (the track parameter), or the end of the track list.
		std::pair<ObjectId, size_t> below(const Project& project, const Json& parameters)
		{
			if (!parameters.contains("track"))
				return {0, project.tracks.size()};
			const ObjectId id = parameters.at("track").get<ObjectId>();
			const auto track = project.trackById.find(id);
			require(track != project.trackById.end(), "no track " + std::to_string(id));
			const ObjectId parent = track->second.parent;
			const std::vector<ObjectId>& list = parent == 0 ? project.tracks : project.trackById.at(parent).children;
			return {parent, static_cast<size_t>(std::find(list.begin(), list.end(), id) - list.begin()) + 1};
		}

		std::vector<ObjectId> ids(const Json& list)
		{
			return list.get<std::vector<ObjectId>>();
		}

		// Keeps the items for which keep is true, in their order.
		template <typename Key, typename T, typename Keep> void keepIf(std::map<Key, T>& items, Keep keep)
		{
			for (auto item = items.begin(); item != items.end();)
				item = keep(item->second) ? std::next(item) : items.erase(item);
		}

		template <typename T, typename Keep> void keepIf(std::vector<T>& items, Keep keep)
		{
			std::vector<T> kept;
			for (T& item : items)
				if (keep(item))
					kept.push_back(std::move(item));
			items = std::move(kept);
		}

		// The range {start, end} of track.import and track.importSources, if given.
		std::optional<std::pair<time::Samples, time::Samples>> rangeOf(const Json& parameters)
		{
			if (!parameters.contains("range"))
				return std::nullopt;
			const time::Samples start = parameters.at("range").at("start").get<time::Samples>();
			const time::Samples end = parameters.at("range").at("end").get<time::Samples>();
			require(start < end, "range must end after its start");
			return std::pair{start, end};
		}

		// Where track.import puts what the file's tracks hold (Import Position and Range, reference manual p. 204):
		// only what starts within range, if given: samples at the project's sample rate from the file's start, as the
		// file is at the project's rate by then; an audio event in a part goes with its part. That moves by offset
		// samples of the project, musical positions by that time in its tempo. Refuses what would start before the
		// project start. First leaves out what the import doesn't bring: what isn't on the tracks of the file that it
		// copies (copied), and the events or automation that options leave out.
		void place(Project& file, const Project& project, time::Samples offset,
			const std::optional<std::pair<time::Samples, time::Samples>>& range, const std::set<ObjectId>& copied,
			CopyOptions options)
		{
			const auto brought = [&copied](const auto& item) { return copied.count(item.track) != 0; };
			const auto withEvents = [&](const auto& item) { return options.events && brought(item); };
			keepIf(file.audioParts, withEvents);
			keepIf(file.audioEvents, withEvents);
			keepIf(file.midiParts, withEvents);
			keepIf(file.markers, withEvents);
			keepIf(file.automation, [&](const AutomationLane& lane) { return options.automation && brought(lane); });
			for (auto& [id, track] : file.trackById)
				if (!options.events || copied.count(id) == 0)
					track.versions.clear();
			const auto move = [&](time::Position& position)
			{
				if (offset == 0)
					return;
				const time::Samples at = time::toSamples(position, project.tempo, project.sampleRate) + offset;
				require(at >= 0,
					"the tracks' events would start before the project start: import them at their relative position "
					"or at the cursor");
				position = time::rebase({time::TimeBase::Linear, at}, position.base, project.tempo, project.sampleRate);
			};
			// ponytail: what starts in the range comes whole, not cut at its ends.
			const auto keep = [&](time::Position& position)
			{
				const time::Samples at = time::toSamples(position, file.tempo, file.sampleRate);
				if (range && (at < range->first || at >= range->second))
					return false;
				move(position);
				return true;
			};
			const auto events = [&](auto& audioParts, auto& audioEvents, auto& midiParts)
			{
				std::set<ObjectId> parts; // the audio parts that stay
				keepIf(audioParts,
					[&](AudioPart& part)
					{
						const bool kept = keep(part.position);
						if (kept)
							parts.insert(part.id);
						return kept;
					});
				keepIf(audioEvents,
					[&](AudioEvent& event)
					{
						if (event.part == 0)
							return keep(event.position);
						if (parts.count(event.part) == 0)
							return false;
						move(event.position);
						return true;
					});
				keepIf(midiParts, [&](MidiPart& part) { return keep(part.position); });
			};
			events(file.audioParts, file.audioEvents, file.midiParts);
			for (auto& [id, track] : file.trackById)
				for (TrackVersion& version : track.versions)
					events(version.audioParts, version.audioEvents, version.midiParts);
			keepIf(file.markers,
				[&](Marker& marker)
				{
					if (!keep(marker.position))
						return false;
					move(marker.end);
					return true;
				});
			for (auto& [id, lane] : file.automation)
			{
				// The trim curve is kept apart from the points, so another position or a range would trim another
				// part of the curve than the one it was written over: freeze it into the points first (#2485).
				if (offset != 0 || range)
					freezeLaneTrim(file, lane);
				keepIf(lane.points, [&](AutomationPoint& point) { return keep(point.position); });
			}
		}

		// The end of what the tracks hold, in samples from the project start: their events, parts, markers and
		// automation points.
		time::Samples contentEnd(const Project& project, const std::set<ObjectId>& tracks)
		{
			const auto at = [&project](const time::Position& position)
			{ return time::toSamples(position, project.tempo, project.sampleRate); };
			time::Samples end = 0;
			for (const auto& [id, event] : project.audioEvents)
			{
				if (tracks.count(event.track) == 0)
					continue;
				const auto clip = project.clips.find(event.clip);
				const bool played = clip != project.clips.end() && project.media.count(clip->second.media) != 0;
				end = std::max(end, played ? eventSpan(project, event).end : at(event.position));
			}
			for (const auto& [id, part] : project.audioParts)
				if (tracks.count(part.track) != 0)
					end = std::max(end, at({part.position.base, part.position.value + part.length}));
			for (const auto& [id, part] : project.midiParts)
				if (tracks.count(part.track) != 0)
					end = std::max(end, at({part.position.base, part.position.value + part.length}));
			for (const auto& [id, marker] : project.markers)
				if (tracks.count(marker.track) != 0)
					end = std::max({end, at(marker.position), at(marker.end)});
			for (const auto& [id, lane] : project.automation)
				if (tracks.count(lane.track) != 0)
					for (const auto& [pointId, point] : lane.points)
						end = std::max(end, at(point.position));
			return end;
		}

		// What an import onto an existing track does with its events and parts (reference manual p. 203).
		enum class Existing : uint8_t
		{
			Replace, // Replace All Events and Parts
			Add,     // Add Events and Parts
			Version, // Create a New Track Version
		};

		// Redirect inputs, outputs and sends, preserving existing children and merging matching copies.
		void reroute(Project& project, ObjectId from, ObjectId to)
		{
			std::set<ObjectId> destinationChildren;
			for (const Bus& bus : project.busses)
				if (bus.parent == to)
					destinationChildren.insert(bus.id);
			std::map<ObjectId, ObjectId> merged;
			for (Bus& bus : project.busses)
				if (bus.parent == from)
				{
					// Keep the existing child and its settings; route the file's matching child to it.
					for (const Bus& other : project.busses)
						if (destinationChildren.count(other.id) != 0 && other.name == bus.name &&
							other.format == bus.format && other.parentChannels == bus.parentChannels &&
							merged.count(other.id) == 0)
							merged[other.id] = bus.id;
					bus.parent = to;
					const std::string problem = busProblem(project, bus);
					require(problem.empty(), "cannot preserve child bus " + std::to_string(bus.id) + ": " + problem);
				}
			keepIf(project.busses, [&merged](const Bus& bus) { return merged.count(bus.id) == 0; });
			const auto destination = [&merged, from, to](ObjectId id)
			{
				if (id == from)
					return to;
				while (merged.count(id) != 0)
					id = merged.at(id);
				return id;
			};
			for (auto& [id, channel] : project.channels)
			{
				channel.input = destination(channel.input);
				channel.output = destination(channel.output);
				for (Send& send : channel.sends)
					send.destination = destination(send.destination);
			}
		}

		// A group, effect, folder, marker or ruler track imported onto the project's track replaces it, with the
		// tracks inside it (reference manual p. 200): the copy takes its place, and what played or sent into its
		// channel goes into the copy's.
		void replaceTrack(ProjectModel& model, Project& project, ObjectId copy, ObjectId id, CommandContext& inner)
		{
			Track& moved = project.trackById.at(copy);
			std::vector<ObjectId>& from =
				moved.parent == 0 ? project.tracks : project.trackById.at(moved.parent).children;
			from.erase(std::find(from.begin(), from.end(), copy));
			const Track& track = project.trackById.at(id);
			std::vector<ObjectId>& into =
				track.parent == 0 ? project.tracks : project.trackById.at(track.parent).children;
			into.insert(std::find(into.begin(), into.end(), id), copy);
			moved.parent = track.parent;
			if (track.channel != 0 && moved.channel != 0)
				reroute(project, track.channel, moved.channel);
			if (project.activeMarkerTrack == id) // the copy has the marker track's data now
				project.activeMarkerTrack = copy;
			model.runEdit("track.remove", project, {{"track", id}}, inner);
		}

		// An audio, instrument or MIDI track imported onto the project's track (reference manual pp. 200, 203-204): the
		// track gets the copy's events and parts as existing says (for version, the caller gave it a new version
		// already), and the copy's other versions after its own; with settings its channel settings, inserts and drum
		// and articulation maps, but its own buttons; with automation its automation instead of the track's, without
		// it none once events or settings come. What played or sent into the copy's channel goes into the track's, and
		// the copy goes. The copy's versions have the IDs they get here already (VersionIds), so that versions of
		// several tracks that shared an ID in the file keep sharing one.
		void mergeTrack(ProjectModel& model, Project& project, ObjectId copy, ObjectId id, CopyOptions options,
			Existing existing, CommandContext& inner)
		{
			// Positions are in the track's time base.
			if (project.trackById.at(copy).timeBase != project.trackById.at(id).timeBase)
				rebaseTrack(project, project.trackById.at(copy), project.trackById.at(id).timeBase, inner);
			if (options.events)
			{
				const auto mine = [id](const auto& item) { return item.track != id; };
				if (existing == Existing::Replace)
				{
					keepIf(project.audioEvents, mine);
					keepIf(project.audioParts, mine);
					keepIf(project.midiParts, mine);
				}
				const auto onto = [copy, id](auto& items)
				{
					for (auto& item : items)
						if (item.second.track == copy)
							item.second.track = id;
				};
				onto(project.audioEvents);
				onto(project.audioParts);
				onto(project.midiParts);
				onto(project.patterns); // which the copy's pattern events play, in its other versions too (#1347)
				Track& source = project.trackById.at(copy);
				Track& track = project.trackById.at(id);
				// Only versions besides the copy's active one give the track a list of its own: one without them keeps
				// storing none (#1629).
				if (source.versions.size() > 1 && track.versions.empty())
					track.versions = versionsOf(track);
				for (TrackVersion& version : source.versions)
				{
					if (version.id == source.activeVersion)
						continue; // its events and parts went onto the track
					if (std::any_of(track.versions.begin(), track.versions.end(),
							[&version](const TrackVersion& other) { return other.name == version.name; }))
						version.name = newVersionName(track);
					for (AudioEvent& event : version.audioEvents)
						event.track = id;
					for (AudioPart& part : version.audioParts)
						part.track = id;
					for (MidiPart& part : version.midiParts)
						part.track = id;
					track.versions.push_back(std::move(version));
				}
				source.versions.clear();
			}
			const Track& source = project.trackById.at(copy);
			Track& track = project.trackById.at(id);
			if (options.settings && source.channel != 0 && track.channel != 0)
			{
				const Channel& old = project.channels.at(track.channel);
				Channel channel = project.channels.at(source.channel);
				for (const ObjectId slot : old.slots) // the track's plugins go, with their automation
				{
					project.slots.erase(slot);
					keepIf(project.automation, [slot](const AutomationLane& lane)
						{ return lane.target.type != AutomationTargetType::Plugin || lane.target.slot != slot; });
					disconnectSideChain(project, inner, slot);
				}
				if (channel.instrument != old.instrument)
					disconnectSideChain(project, inner, old.id);
				channel.id = old.id;
				channel.track = id;
				if (lockedByFreeze(project, old)) // the freeze file has the track's
					channel.delay = old.delay;
				channel.mute = old.mute;
				channel.solo = old.solo;
				channel.listen = old.listen;
				channel.monitor = old.monitor;
				channel.recordEnable = old.recordEnable;
				for (const ObjectId slot : channel.slots)
					project.slots.at(slot).channel = channel.id;
				project.channels.at(source.channel).slots.clear();
				project.channels[channel.id] = std::move(channel);
				track.drumMap = source.drumMap;
				track.articulationMap = source.articulationMap;
				track.dynamicsMapping = source.dynamicsMapping;
				// The copy's quick controls, which the copier moved to the inserts the track has now (p. 243).
				track.quickControls = source.quickControls;
				track.quickControlTracks = {};
				// Its modulators, too.
				keepIf(project.modulators, [id](const Modulator& modulator) { return modulator.track != id; });
				for (Modulator& modulator : project.modulators)
					if (modulator.track == copy)
						modulator.track = id;
			}
			// Without automation, importing events or settings resets the track's (the note on Automation, p. 204).
			if (options.automation || options.events || options.settings)
				keepIf(project.automation, [id](const AutomationLane& lane) { return lane.track != id; });
			if (options.automation)
				for (auto& [laneId, lane] : project.automation)
					if (lane.track == copy)
						lane.track = id;
			if (source.channel != 0 && track.channel != 0)
				reroute(project, source.channel, track.channel);
			// The lanes of a drum track's patterns take the names of its pads, which may be the copy's now (#1567).
			if (const Channel* drums = drumChannelOf(project, id))
				syncDrumLanes(project, *drums, inner);
			model.runEdit("track.remove", project, {{"track", copy}}, inner);
		}

		// Gives a track the sound of a preset's track (reference manual pp. 238-240): its channel's sections, fader
		// and pan, inserts, MIDI settings and instrument, and for MIDI and instrument tracks its color. Not its name,
		// routing, sends, buttons or notes.
		bool applyPreset(const ProjectModel& model, Project& project, ObjectId id, const Project& preset,
			ObjectId source, TrackCopier& copier, CommandContext& context)
		{
			Track& track = project.trackById.at(id);
			const Track& original = preset.trackById.at(source);
			const bool hadModulators = std::any_of(project.modulators.begin(), project.modulators.end(),
				[id](const Modulator& modulator) { return modulator.track == id; });
			keepIf(project.modulators, [id](const Modulator& modulator) { return modulator.track != id; });
			if (track.type == TrackType::Midi || track.type == TrackType::Instrument)
				track.color = original.color;
			Channel& channel = project.channels.at(track.channel);
			const Channel& sound = preset.channels.at(original.channel);
			channel.sections = sound.sections;
			channel.volume = std::min(sound.volume, project.maxVolume);
			channel.pan = sound.pan;
			channel.panner = sound.panner;
			channel.panLeft = sound.panLeft;
			channel.panRight = sound.panRight;
			channel.panBypass = sound.panBypass;
			channel.midiVolume = sound.midiVolume;
			channel.midiPan = sound.midiPan;
			// A preset that keeps one of a MIDI track's channel and patch leaves the other as the track has it
			// (p. 238). An external instrument's patch always comes with its instrument.
			if (preset.presetKeeps != "channel" || original.type != TrackType::Midi)
			{
				channel.program = sound.program;
				channel.bank = sound.bank;
			}
			if (preset.presetKeeps != "patch")
				channel.midiChannel = sound.midiChannel;
			channel.device = sound.device;
			if (!lockedByFreeze(project, channel)) // else the freeze file has the track's
				channel.delay = sound.delay;
			channel.modifiers = sound.modifiers;
			const Channel before = channel;
			channel.midiInserts = sound.midiInserts;
			channel.midiSends = sound.midiSends;
			removeMidiEffectLanes(project, context, before, channel);
			for (midi::EffectSlot& slot : channel.midiSends.slots)
				slot.output = 0; // the preset's tracks aren't this project's
			if (channel.instrument != sound.instrument)
			{
				channel.sample = 0;               // only the sampler plays one (#180), as with channel.set
				channel.instrumentBypass = false; // that of the external instrument it replaces
				channel.pads.clear();
				channel.clearInstrumentSideChain();
				disconnectSideChain(project, context, channel.id);
			}
			channel.instrument = sound.instrument;
			channel.instrumentParameters = sound.instrumentParameters;
			channel.instrumentState = sound.instrumentState; // a hosted instrument's (#73)
			channel.settingsB = false;                       // the preset's settings are A
			channel.otherParameters.reset();
			channel.otherInstrumentState.reset();
			if (sound.instrument == "sampler") // its sample, as copies take it (#1503)
				channel.sample = copier.clip(sound.sample, samplerPoolFolder);
			if (sound.instrument == "drumMachine") // the pads with their names and samples, as copies take them (#1361)
			{
				channel.pads = sound.pads;
				for (auto& [pad, drum] : channel.pads)
					drum.sample = copier.clip(drum.sample, drumPoolFolder);
				syncDrumLanes(project, channel, context);
			}
			if (channel.format != ChannelFormat::None)
			{
				std::vector<Slot> slots;
				slots.reserve(sound.slots.size());
				for (const ObjectId slot : sound.slots)
					slots.push_back(preset.slots.at(slot));
				replaceSlots(project, context, channel.id, slots);
			}
			// The preset's quick controls (p. 243), a plugin target on the track's copy of its insert.
			for (size_t slot = 0; slot < g_maxQuickControls; ++slot)
			{
				std::optional<AutomationTarget> control = original.quickControls.at(slot);
				const auto insert =
					control ? std::find(sound.slots.begin(), sound.slots.end(), control->slot) : sound.slots.end();
				if (control && control->type == AutomationTargetType::Plugin)
				{
					if (insert == sound.slots.end() || channel.slots.size() != sound.slots.size())
						control.reset();
					else
						control->slot = channel.slots.at(static_cast<size_t>(insert - sound.slots.begin()));
				}
				track.quickControls.at(slot) = control;
				track.quickControlTracks.at(slot) = 0;
			}
			context.emit("track.changed", {{"track", toJson(track)}});
			context.emit("channel.changed", {{"channel", toJson(channel)}});
			for (const ObjectId slot : channel.slots)
				context.emit("plugin.added", {{"slot", model.describeSlot(project, slot)}});
			return hadModulators;
		}
		const Channel& instrumentChannel(const Project& project, const Json& parameters)
		{
			const ObjectId id = parameters.at("channel").get<ObjectId>();
			const auto channel = project.channels.find(id);
			require(channel != project.channels.end(), "no channel " + std::to_string(id));
			const auto track = project.trackById.find(channel->second.track);
			require(track != project.trackById.end() && hostsInstrument(track->second.type) &&
					!channel->second.instrument.empty(),
				"channel has no loaded instrument");
			return channel->second;
		}

		fs::path instrumentPresetFile(const Engine& engine, const std::string& name)
		{
			const std::string problem = fileNameProblem(name);
			require(problem.empty(), problem);
			require(!engine.settingsDirectory().empty(), "there is no settings folder to keep instrument presets in");
			return engine.settingsDirectory() / "Instrument Presets" / fs::u8path(name + g_extension);
		}

		// An existing preset's file, for the commands that change the library.
		fs::path existingPresetFile(const Engine& engine, const std::string& name)
		{
			fs::path file = instrumentPresetFile(engine, name);
			std::error_code error;
			require(fs::is_regular_file(file, error), "there is no instrument preset " + name);
			return file;
		}

		// The default presets (reference manual p. 988): each instrument's preset name, in a JSON object next to the
		// presets. Empty without a settings folder or a readable file.
		fs::path defaultPresetsFile(const Engine& engine)
		{
			return engine.settingsDirectory() / "Instrument Presets" / "Default Presets.json";
		}

		Json defaultPresets(const Engine& engine)
		{
			if (engine.settingsDirectory().empty())
				return Json::object();
			const std::optional<std::string> text = files::readFile(defaultPresetsFile(engine));
			Json defaults = text ? Json::parse(*text, nullptr, false) : Json::object();
			if (!defaults.is_object())
				return Json::object();
			for (auto entry = defaults.begin(); entry != defaults.end();)
				entry = entry.value().is_string() ? std::next(entry) : defaults.erase(entry);
			return defaults;
		}

		void setDefaultPresets(const Engine& engine, const Json& defaults)
		{
			files::writeAtomically(defaultPresetsFile(engine), defaults.dump(1, '\t'));
		}

		// The attributes a preset was saved with (the Attribute Inspector, reference manual pp. 795, 989), by preset
		// name, in a JSON object next to the presets, as the default presets are.
		constexpr std::array<const char*, 7> g_presetAttributes = {
			"category", "subCategory", "style", "subStyle", "character", "author", "comment"};

		fs::path presetAttributesFile(const Engine& engine)
		{
			return engine.settingsDirectory() / "Instrument Presets" / "Preset Attributes.json";
		}

		Json presetAttributes(const Engine& engine)
		{
			if (engine.settingsDirectory().empty())
				return Json::object();
			const std::optional<std::string> text = files::readFile(presetAttributesFile(engine));
			const Json attributes = text ? Json::parse(*text, nullptr, false) : Json::object();
			return attributes.is_object() ? attributes : Json::object();
		}

		// Sets or, with an empty object, drops one preset's attributes.
		void setPresetAttributes(const Engine& engine, const std::string& name, const Json& attributes)
		{
			Json all = presetAttributes(engine);
			if (attributes.empty() && !all.contains(name))
				return;
			if (attributes.empty())
				all.erase(name);
			else
				all[name] = attributes;
			files::writeAtomically(presetAttributesFile(engine), all.dump(1, '\t'));
		}

		const Channel& presetInstrument(const Project& preset)
		{
			require(preset.tracks.size() == 1, "not a single instrument preset");
			const Track& track = preset.trackById.at(preset.tracks.front());
			require(hostsInstrument(track.type) && track.channel != 0, "not an instrument preset");
			const Channel& channel = preset.channels.at(track.channel);
			require(!channel.instrument.empty(), "preset has no instrument");
			return channel;
		}

		// Loads the sound of the preset file into the channel's instrument, which must be the preset's: parameter
		// values, sample and pads, with their media imported into the pool.
		void applySound(Project& project, ObjectId channelId, const fs::path& file, CommandContext& context)
		{
			const Project preset = load(file);
			const Channel& sound = presetInstrument(preset);
			Channel& channel = project.channels.at(channelId);
			require(channel.instrument == sound.instrument, "preset belongs to another instrument");
			TrackCopier copier(preset, project, {}, 0, nullptr);
			channel.instrumentParameters = sound.instrumentParameters;
			channel.sample = copier.clip(sound.sample, samplerPoolFolder);
			channel.pads = sound.pads;
			for (auto& [pad, drum] : channel.pads)
				drum.sample = copier.clip(drum.sample, drumPoolFolder);
			if (channel.instrument == "drumMachine")
				syncDrumLanes(project, channel, context);
		}

		// The instrument a preset file holds; empty if it isn't a readable instrument preset.
		std::string presetInstrumentName(const fs::path& file)
		{
			try
			{
				return presetInstrument(load(file, false)).instrument;
			}
			catch (const std::exception&)
			{
				return {};
			}
		}

		void registerPresetLibrary(ProjectModel& model, Engine& engine)
		{
			const Json string = {{"type", "string"}};
			engine.registerCommand(
				{"instrument.renamePreset", 1,
					"Renames the user sound preset name to newName, which no other preset may have (Preset "
					"Management, reference manual p. 983). A default preset stays the default under its new name. "
					"Changes no project or history. Announces instrument.presetsChanged with newName as name.",
					objectSchema({{"name", string}, {"newName", string}}, {"name", "newName"}),
					objectSchema(Json::object()), false},
				[&engine](CommandContext& context)
				{
					const auto name = context.parameters().at("name").get<std::string>();
					const auto newName = context.parameters().at("newName").get<std::string>();
					const fs::path file = existingPresetFile(engine, name);
					const fs::path renamed = instrumentPresetFile(engine, newName);
					std::error_code error;
					require(!fs::exists(renamed, error) || fs::equivalent(file, renamed, error),
						"there already is an instrument preset " + newName);
					fs::rename(file, renamed);
					const Json attributes = presetAttributes(engine).value(name, Json::object());
					setPresetAttributes(engine, name, Json::object());
					setPresetAttributes(engine, newName, attributes);
					Json defaults = defaultPresets(engine);
					bool changed = false;
					for (Json& preset : defaults) // each instrument's default preset name
						if (preset == name)
						{
							preset = newName;
							changed = true;
						}
					if (changed)
						setDefaultPresets(engine, defaults);
					context.emit("instrument.presetsChanged", {{"name", newName}});
					return Json::object();
				});
			engine.registerCommand(
				{"instrument.removePreset", 1,
					"Removes the user sound preset name from the library (Preset Management, reference manual p. "
					"983); an instrument whose default preset it was has none any more. Changes no project or "
					"history. Announces instrument.presetsChanged with name.",
					objectSchema({{"name", string}}, {"name"}), objectSchema(Json::object()), false},
				[&engine](CommandContext& context)
				{
					const auto name = context.parameters().at("name").get<std::string>();
					fs::remove(existingPresetFile(engine, name));
					setPresetAttributes(engine, name, Json::object());
					Json defaults = defaultPresets(engine);
					const auto size = defaults.size();
					for (auto entry = defaults.begin(); entry != defaults.end();)
						entry = entry.value() == name ? defaults.erase(entry) : std::next(entry);
					if (defaults.size() != size)
						setDefaultPresets(engine, defaults);
					context.emit("instrument.presetsChanged", {{"name", name}});
					return Json::object();
				});
			engine.registerCommand(
				{"instrument.setDefaultPreset", 1,
					"Makes the user sound preset name the default preset of the built-in instrument (Default "
					"Preset, reference manual p. 988), or clears it with an empty name. track.add, "
					"instrument.createRack and channel.set load the default preset's sound into each new instance "
					"of that instrument, in the same undo step, also inside history.transaction; sampler.create and "
					"drum.create keep the sound they bring. A missing or unreadable preset leaves the "
					"instrument's defaults. Changes no project or history. Announces instrument.presetsChanged.",
					objectSchema({{"instrument", string}, {"name", string}}, {"instrument", "name"}),
					objectSchema(Json::object()), false},
				[&engine](CommandContext& context)
				{
					const auto instrument = context.parameters().at("instrument").get<std::string>();
					const auto name = context.parameters().at("name").get<std::string>();
					const processors::BuiltinInfo* info = processors::findBuiltin(instrument);
					require(info != nullptr && info->instrument, "no built-in instrument " + instrument);
					require(!engine.settingsDirectory().empty(),
						"there is no settings folder to keep instrument presets in");
					Json defaults = defaultPresets(engine);
					if (name.empty())
					{
						defaults.erase(instrument);
					}
					else
					{
						require(presetInstrumentName(existingPresetFile(engine, name)) == instrument,
							"preset belongs to another instrument");
						defaults[instrument] = name;
					}
					setDefaultPresets(engine, defaults);
					context.emit("instrument.presetsChanged", {{"name", name}});
					return Json::object();
				});
			model.setInstrumentLoaded(
				[&model, &engine](Project& project, ObjectId channel, CommandContext& context)
				{
					const Json defaults = defaultPresets(engine);
					const auto preset = defaults.find(project.channels.at(channel).instrument);
					if (preset == defaults.end())
						return;
					try
					{
						Project loaded = project;
						applySound(loaded, channel, instrumentPresetFile(engine, preset->get<std::string>()), context);
						model.announceChange(project, loaded, context);
						project = std::move(loaded);
					}
					catch (const std::exception&)
					{
						return; // a missing or unreadable default leaves the instrument at its defaults
					}
				});
		}

		// Instrument presets use the same embedded-media format and clip copying as track presets, but carry only
		// the instrument's current sound. Channel settings, routing, activation and the other A/B bank stay put.
		void registerInstrumentPresets(ProjectModel& model, Engine& engine)
		{
			const Json id = {{"type", "integer"}};
			const Json string = {{"type", "string"}};
			const Json channelAndName = objectSchema({{"channel", id}, {"name", string}}, {"channel", "name"});
			Json attributeProperties = Json::object();
			for (const char* attribute : g_presetAttributes)
				attributeProperties[attribute] = string;
			const Json attributes = objectSchema(attributeProperties);
			Json saveParameters = channelAndName;
			saveParameters["properties"]["attributes"] = attributes;
			engine.registerCommand(
				{"instrument.savePreset", 1,
					"Saves the loaded built-in instrument's current parameter values, sampler sample and drum pads "
					"as a named user sound preset (reference manual pp. 988-990), replacing that name. Embeds sample "
					"media in a DAWproject file in Instrument Presets in the settings folder; missing files are "
					"reported. Includes neither channel/track settings nor activation, automation or the other A/B "
					"bank. Optional attributes describe the preset (the Attribute Inspector, reference manual pp. 795, "
					"989): "
					"category, subCategory, style, subStyle, character, author and comment, as text; empty ones are "
					"left out, and saving replaces the ones the name had. Changes no project or history. Announces "
					"instrument.presetsChanged with name.",
					saveParameters,
					objectSchema(
						{{"file", string}, {"missing", {{"type", "array"}, {"items", string}}}}, {"file", "missing"}),
					false},
				[&model, &engine](CommandContext& context)
				{
					const auto name = context.parameters().at("name").get<std::string>();
					const fs::path file = instrumentPresetFile(engine, name);
					const Channel& original = instrumentChannel(model.project(), context.parameters());
					Project source = model.project();
					Channel channel;
					channel.id = original.id;
					channel.track = original.track;
					channel.format = original.format;
					channel.instrument = original.instrument;
					channel.instrumentParameters = original.instrumentParameters;
					channel.sample = original.sample;
					channel.pads = original.pads;
					Track track;
					track.id = original.track;
					track.channel = original.id;
					track.type = TrackType::Instrument;
					track.name = original.instrument;
					source.trackById[track.id] = track;
					source.tracks = {track.id};
					source.channels[channel.id] = std::move(channel);
					source.busses.clear();
					Json missing = save(tracksFile(source, {track.id}, {false, true, false}), file, true);
					Json attributes = context.parameters().value("attributes", Json::object());
					for (auto entry = attributes.begin(); entry != attributes.end();)
						entry = entry->get<std::string>().empty() ? attributes.erase(entry) : std::next(entry);
					setPresetAttributes(engine, name, attributes);
					context.emit("instrument.presetsChanged", {{"name", name}});
					return Json{{"file", file.u8string()}, {"missing", std::move(missing)}};
				});
			engine.registerCommand(
				{"instrument.presets", 1,
					"Lists readable user instrument sound presets by name with file, instrument, default (the "
					"instrument's default preset, instrument.setDefaultPreset) and the attributes they were saved "
					"with (instrument.savePreset). Optional channel "
					"filters to that loaded instrument and returns its track and instrument; without it track is 0 "
					"and instrument empty. Unreadable files are skipped. readOnly is true without a settings folder.",
					objectSchema({{"channel", id}}),
					objectSchema({{"presets", {{"type", "array"}}}, {"instrument", string}, {"track", id},
									 {"readOnly", {{"type", "boolean"}}}},
						{"presets", "instrument", "track", "readOnly"}),
					true},
				[&model, &engine](CommandContext& context)
				{
					const Channel* channel = context.parameters().contains("channel")
						? &instrumentChannel(model.project(), context.parameters())
						: nullptr;
					const std::string instrument = channel != nullptr ? channel->instrument : std::string();
					std::vector<fs::path> files;
					std::error_code error;
					if (!engine.settingsDirectory().empty())
						for (const auto& entry :
							fs::directory_iterator(engine.settingsDirectory() / "Instrument Presets", error))
							if (entry.path().extension() == g_extension && entry.is_regular_file(error))
								files.push_back(entry.path());
					std::sort(files.begin(), files.end());
					const Json defaults = defaultPresets(engine);
					const Json attributes = presetAttributes(engine);
					Json presets = Json::array();
					for (const fs::path& file : files)
						try
						{
							const Project preset = load(file, false);
							const Channel& sound = presetInstrument(preset);
							if (instrument.empty() || sound.instrument == instrument)
							{
								const std::string name = file.stem().u8string();
								presets.push_back(
									{{"name", name}, {"file", file.u8string()}, {"instrument", sound.instrument},
										{"default", defaults.value(sound.instrument, std::string()) == name},
										{"attributes", attributes.value(name, Json::object())}});
							}
						}
						catch (const std::exception&)
						{
							continue; // unrelated or unreadable files are not offered
						}
					return Json{{"presets", std::move(presets)}, {"instrument", instrument},
						{"track", channel != nullptr ? channel->track : 0},
						{"readOnly", engine.settingsDirectory().empty()}};
				});
			model.addEdit(engine,
				{"instrument.loadPreset", 1,
					"Loads a user sound preset into a track instrument or rack return with the same built-in "
					"instrument (reference manual pp. 988-990). Replaces current parameter values and shared sample "
					"and drum pad assignments, importing embedded media into the pool. Leaves channel settings, "
					"routing, activation, automation and the other A/B bank unchanged. One undo step; returns channel. "
					"Emits channel.changed and the imported pool/media/clip events.",
					channelAndName, objectSchema({{"channel", id}}, {"channel"}), false},
				"Load instrument preset",
				[&model, &engine](Project& project, CommandContext& context)
				{
					const ObjectId channelId = instrumentChannel(project, context.parameters()).id;
					const auto name = context.parameters().at("name").get<std::string>();
					const fs::path file = instrumentPresetFile(engine, name);
					std::error_code error;
					require(fs::is_regular_file(file, error), "there is no instrument preset " + name);
					const Project before = project;
					applySound(project, channelId, file, context);
					model.announceChange(before, project, context);
					return Json{{"channel", channelId}};
				});
		}

	}

	void registerTrackPresetCommands(ProjectModel& model, Engine& engine)
	{
		registerInstrumentPresets(model, engine);
		registerPresetLibrary(model, engine);
		const Json idSchema = {{"type", "integer"}};
		const Json idsSchema = {{"type", "array"}, {"items", idSchema}, {"minItems", 1}};
		const Json stringSchema = {{"type", "string"}};
		const Json booleanSchema = {{"type", "boolean"}};
		const Json numberSchema = {{"type", "number"}};
		const Json samplesSchema = {{"type", "integer"}}; // a position in samples
		const Json missingSchema = {{"type", "array"}, {"items", stringSchema},
			{"description",
				"The media files that are missing, which the file refers to where they were instead of having them "
				"in it."}};
		const Json fileResult = objectSchema({{"file", stringSchema}}, {"file"});
		const Json tracksResult = objectSchema({{"tracks", {{"type", "array"}, {"items", idSchema}}}}, {"tracks"});
		const Json skippedSchema = {{"type", "array"},
			{"items",
				objectSchema(
					{{"id", idSchema}, {"name", stringSchema}, {"type", stringSchema}}, {"id", "name", "type"})}};

		engine.registerCommand(
			{"track.savePreset", 1,
				"Saves the sound of tracks as the track preset name (Save Track Preset, reference manual p. 239), "
				"replacing a preset of that name: of one track, or of several as a multi-track preset (p. 241), "
				"which keeps them in the order of the track list, whatever the order of tracks. "
				"Audio, instrument, MIDI, group and effect tracks have one: their channel's pre section, equalizer, "
				"strip, fader, pan and inserts, their delay (which loading leaves on a track where a freeze locks it, "
				"channel.set), MIDI modifiers, inserts, sends, volume, pan, program, bank and device, the MIDI channel "
				"(channel.set midiChannel), the instrument with its parameters "
				"and a drum machine's pads, the color, and the quick control assignments (quickControl.list, p. 243; "
				"not those of other tracks' parameters) and the modulators (modulator.list), which track.addFromPreset "
				"adds. The folder of a layered instrument (layered.list) saves the "
				"whole instrument: its folder, source and layers with their filters. Presets are DAWproject files in "
				"the folder Track "
				"Presets in the user settings' folder, with the media files of a sampler's and drum pads' samples in "
				"them; a file that is missing is referred to where it was (missing). keep: of the MIDI tracks' MIDI "
				"channel and "
				"patch (program and bank) only the channel or only the patch (p. 238), the other left at its default, "
				"which loading the preset leaves as the track has it; without it both. Refused without a MIDI track "
				"among tracks. Changes nothing in the project. "
				"Announces track.presetsChanged with name. Returns the preset's file and the media files that are "
				"missing.",
				objectSchema({{"tracks", idsSchema}, {"name", stringSchema},
								 {"keep", {{"type", "string"}, {"enum", {"channel", "patch"}}}}},
					{"tracks", "name"}),
				objectSchema({{"file", stringSchema}, {"missing", missingSchema}}, {"file", "missing"}), false},
			[&model, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string name = parameters.at("name").get<std::string>();
				const std::string problem = fileNameProblem(name);
				require(problem.empty(), problem);
				const Project& project = model.project();
				std::vector<ObjectId> tracks = ids(parameters.at("tracks"));
				for (const ObjectId id : tracks)
				{
					const auto track = project.trackById.find(id);
					require(track != project.trackById.end(), "no track " + std::to_string(id));
					require(presettable(track->second.type) || isLayeredFolder(project, id),
						std::string(trackTypeName(track->second.type)) +
							" tracks have no track presets: audio, instrument, MIDI, group and effect tracks have, "
							"and the folder of a layered instrument");
				}
				// A layered instrument's source comes along where it is outside the folder (#1854).
				for (const LayeredInstrument& layered : project.layered)
					if (std::count(tracks.begin(), tracks.end(), layered.folder) != 0 &&
						std::count(tracks.begin(), tracks.end(), layered.source) == 0)
						tracks.push_back(layered.source);
				const std::string keep = parameters.value("keep", std::string());
				require(keep.empty() || keep == "channel" || keep == "patch", "keep is channel or patch");
				require(keep.empty() ||
						std::any_of(tracks.begin(), tracks.end(),
							[&project](ObjectId id) { return project.trackById.at(id).type == TrackType::Midi; }),
					"keep is for MIDI tracks, and none of tracks is a MIDI track");
				Project preset = tracksFile(model.asSaved(), tracks, {false, true, false});
				preset.presetKeeps = keep;
				for (auto& [id, channel] : preset.channels)
				{
					channel.settingsB = false; // the settings it plays are the preset's A, for every preset command
					channel.otherParameters.reset();
					channel.otherInstrumentState.reset();
					const auto track = preset.trackById.find(channel.track);
					if (track == preset.trackById.end() || track->second.type != TrackType::Midi)
						continue;
					if (keep == "channel")
					{
						channel.program.reset();
						channel.bank.reset();
					}
					else if (keep == "patch")
					{
						channel.midiChannel.reset();
					}
				}
				const fs::path file = presetFile(engine, name);
				Json missing = save(preset, file, true); // with the samples (#1503)
				context.emit("track.presetsChanged", {{"name", name}});
				return Json{{"file", file.u8string()}, {"missing", std::move(missing)}};
			});
		engine.registerCommand(
			{"track.presets", 1,
				"The track presets (track.savePreset), sorted by name: each a name, its file and the types of its "
				"tracks from top to bottom, which the tracks it goes to must have; keeps of a preset saved with keep: "
				"channel or patch, which of the two it gives MIDI tracks.",
				objectSchema(Json::object()),
				objectSchema(
					{{"presets",
						{{"type", "array"},
							{"items",
								objectSchema({{"name", stringSchema}, {"file", stringSchema},
												 {"tracks", {{"type", "array"}, {"items", stringSchema}}},
												 {"keeps", {{"type", "string"}, {"enum", {"channel", "patch"}}}}},
									{"name", "file", "tracks"})}}}},
					{"presets"}),
				true},
			[&engine](CommandContext&)
			{
				std::vector<fs::path> files;
				std::error_code error;
				if (!engine.settingsDirectory().empty())
					for (const fs::directory_entry& entry :
						fs::directory_iterator(engine.settingsDirectory() / g_presets, error))
						if (entry.path().extension() == g_extension && entry.is_regular_file(error))
							files.push_back(entry.path());
				std::sort(files.begin(), files.end());
				Json presets = Json::array();
				for (const fs::path& file : files)
				{
					Json entry = {
						{"name", file.stem().u8string()}, {"file", file.u8string()}, {"tracks", Json::array()}};
					try
					{
						const Project preset = load(file, false);
						for (const ObjectId id : preset.trackOrder())
							entry["tracks"].push_back(trackTypeName(preset.trackById.at(id).type));
						if (!preset.presetKeeps.empty())
							entry["keeps"] = preset.presetKeeps;
					}
					catch (const std::exception&)
					{
						continue; // not a preset GNUbase can read
					}
					presets.push_back(std::move(entry));
				}
				return Json{{"presets", std::move(presets)}};
			});
		engine.registerCommand(
			{"track.renamePreset", 1,
				"Renames the user track preset name to newName, which no other preset may have. Changes no project or "
				"history. Announces track.presetsChanged with newName as name.",
				objectSchema({{"name", stringSchema}, {"newName", stringSchema}}, {"name", "newName"}),
				objectSchema(Json::object()), false},
			[&engine](CommandContext& context)
			{
				const auto name = context.parameters().at("name").get<std::string>();
				const auto newName = context.parameters().at("newName").get<std::string>();
				const std::string problem = pathNameProblem(name);
				require(problem.empty(), problem);
				std::error_code error;
				const fs::path file = presetFile(engine, name);
				require(fs::is_regular_file(file, error), "there is no track preset " + name);
				const std::string targetProblem = fileNameProblem(newName);
				require(targetProblem.empty(), targetProblem);
				const fs::path renamed = presetFile(engine, newName);
				if (name == newName)
					return Json::object();
				// Where the file system ignores letter case, a change of case only finds the preset itself.
				require(!fs::exists(renamed, error) || fs::equivalent(file, renamed, error),
					"there already is a track preset " + newName);
				fs::rename(file, renamed, error);
				require(!error, "cannot rename the track preset: " + error.message());
				context.emit("track.presetsChanged", {{"name", newName}});
				return Json::object();
			});
		engine.registerCommand(
			{"track.removePreset", 1,
				"Removes the user track preset name from the library. Changes no project or history. Announces "
				"track.presetsChanged with name.",
				objectSchema({{"name", stringSchema}}, {"name"}), objectSchema(Json::object()), false},
			[&engine](CommandContext& context)
			{
				const auto name = context.parameters().at("name").get<std::string>();
				const std::string problem = pathNameProblem(name);
				require(problem.empty(), problem);
				const fs::path file = presetFile(engine, name);
				std::error_code error;
				require(fs::is_regular_file(file, error), "there is no track preset " + name);
				fs::remove(file, error);
				require(!error, "cannot remove the track preset: " + error.message());
				context.emit("track.presetsChanged", {{"name", name}});
				return Json::object();
			});
		model.addEdit(engine,
			{"track.loadPreset", 1,
				"Gives tracks the sound of a track preset (Load Track Preset, reference manual pp. 239-243), in one "
				"undo step: what track.savePreset keeps, not their names, routing, sends or buttons. Their inserts are "
				"replaced by copies of the preset's, the automation of the plugins they had goes with them, and their "
				"modulators are replaced by copies of the preset's, with connections to the track's inserts and "
				"parameters, a trigger track and side-chain sources that the preset has among its tracks remapped to "
				"the tracks' copies; a side-chain source that would make a routing loop with the tracks' routing or "
				"the preset's other side-chain sources is left out. The "
				"tracks must be as many as the preset's, and of the same types in the same order: the first of tracks "
				"gets the sound of the preset's top track, and so on. A preset with an instrument is refused for a "
				"return that plays another instrument's output (instrument.setOutputActive). Faders above the "
				"project's fader top come down "
				"to it. A layered instrument's preset is refused: track.addFromPreset adds it. A sampler's sample and "
				"a drum machine's pads with their names and samples come along, their "
				"clips into the pool unless it has the same ones, their files shared with the project's that have the "
				"same audio, and the lanes of a drum track's patterns take the "
				"pads' names. Emits track.changed, channel.changed, plugin.removed, plugin.added, modulators.changed, "
				"media.added, poolFolder.added (a drum pad's clips go into the pool folder Drum Machine), clip.added "
				"and pattern.changed.",
				objectSchema({{"tracks", idsSchema}, {"name", stringSchema}}, {"tracks", "name"}), tracksResult, false},
			"Load track preset",
			[&model, &engine](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string name = parameters.at("name").get<std::string>();
				const Project preset = loadPreset(engine, name);
				require(preset.layered.empty(),
					"the track preset " + name + " is a layered instrument: track.addFromPreset adds it");
				const std::vector<ObjectId> sources = preset.trackOrder();
				const std::vector<ObjectId> tracks = ids(parameters.at("tracks"));
				require(tracks.size() == sources.size(),
					"the track preset " + name + " is for " + std::to_string(sources.size()) +
						(sources.size() == 1 ? " track" : " tracks") + ", not " + std::to_string(tracks.size()));
				for (size_t i = 0; i < tracks.size(); ++i)
				{
					const auto track = project.trackById.find(tracks[i]);
					require(track != project.trackById.end(), "no track " + std::to_string(tracks[i]));
					const TrackType type = preset.trackById.at(sources[i]).type;
					require(track->second.type == type,
						"track " + std::to_string(tracks[i]) + " is not of the type " + trackTypeName(type) +
							" that the preset has there: presets go to tracks of their types, in their order");
					// A return that plays another instrument's output loads none, as with channel.set (#73).
					const Track& source = preset.trackById.at(sources[i]);
					require(source.channel == 0 || preset.channels.at(source.channel).instrument.empty() ||
							project.channels.at(track->second.channel).instrumentOutput.channel == 0,
						"channel " + std::to_string(track->second.channel) + " plays an output of another instrument");
				}
				// The clips the preset's sampler and drum pads play come into the pool, unless the project has them.
				const ObjectId firstNew = project.nextId;
				TrackCopier copier(preset, project, {}, 0, nullptr);
				bool removedModulators = false;
				for (size_t i = 0; i < tracks.size(); ++i)
					removedModulators = applyPreset(model, project, tracks[i], preset, sources[i], copier, context) ||
						removedModulators;
				std::map<ObjectId, ObjectId> trackCopies;
				std::map<ObjectId, ObjectId> slotCopies;
				for (size_t i = 0; i < tracks.size(); ++i)
				{
					trackCopies[sources[i]] = tracks[i];
					const Track& fromTrack = preset.trackById.at(sources[i]);
					const Track& toTrack = project.trackById.at(tracks[i]);
					if (fromTrack.channel == 0 || toTrack.channel == 0)
						continue;
					const Channel& fromChannel = preset.channels.at(fromTrack.channel);
					const Channel& toChannel = project.channels.at(toTrack.channel);
					if (fromChannel.slots.size() != toChannel.slots.size())
						continue;
					for (size_t slot = 0; slot < fromChannel.slots.size(); ++slot)
						slotCopies[fromChannel.slots[slot]] = toChannel.slots[slot];
				}
				const bool copiedModulators = copyModulators(
					preset, project,
					[&trackCopies](ObjectId id) -> ObjectId
					{
						const auto found = trackCopies.find(id);
						return found == trackCopies.end() ? ObjectId{0} : found->second;
					},
					[&slotCopies](ObjectId id) -> ObjectId
					{
						const auto found = slotCopies.find(id);
						return found == slotCopies.end() ? ObjectId{0} : found->second;
					});
				if (removedModulators || copiedModulators)
					context.emit("modulators.changed", {{"modulators", modulatorsJson(project)}});
				for (const ObjectId media : copier.addedMedia())
					context.emit("media.added", {{"media", toJson(project.media.at(media))}});
				for (auto folder = project.poolFolders.lower_bound(firstNew); folder != project.poolFolders.end();
					++folder)
					context.emit("poolFolder.added", {{"folder", toJson(folder->second)}});
				for (auto clip = project.clips.lower_bound(firstNew); clip != project.clips.end(); ++clip)
					context.emit("clip.added", {{"clip", toJson(project, clip->second)}});
				return Json{{"tracks", tracks}};
			});
		model.addEdit(engine,
			{"track.addFromPreset", 1,
				"Adds the tracks of a track preset with its sound (Use Track Preset, reference manual p. 199), below "
				"track in its folder or else at the bottom of the track list. Sends to group and effect channels go "
				"to the project's tracks with the same name, outputs to its busses with the same name or else the "
				"main output. Faders and send levels above the project's fader top come down to it. Emits track.added "
				"and track.reordered. Child destinations follow copied parents. Refused if remapped recording inputs "
				"would make a routing loop. Returns the new tracks.",
				objectSchema({{"name", stringSchema}, {"track", idSchema}}, {"name"}), tracksResult, false},
			"Add tracks from preset",
			[&model, &engine](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Project preset = loadPreset(engine, parameters.at("name").get<std::string>());
				const auto [parent, index] = below(project, parameters);
				const Project before = project;
				const Copied copied = copyTracks(preset, project, preset.tracks, {}, parent, index);
				model.announceChange(before, project, context);
				return Json{{"tracks", copied.tracks}};
			});

		engine.registerCommand(
			{"track.export", 1,
				"Exports tracks as a track archive (Export Selected Tracks, reference manual pp. 205-206): a "
				"DAWproject file with the tracks, a folder with the tracks inside it, their channels, events, patterns "
				"and automation, which track.import imports into other projects and other applications open as a "
				"project. The project's sample rate, tempo, time signatures, fader top and busses come along so that "
				"positions, volumes and routing mean the same. Child destinations follow exported parents. "
				"copyMedia (default true) copies the media files into "
				"the archive, otherwise it refers to them where they are, and they are no new files "
				"(project.newFiles) any more; those that are missing it refers to where they were (missing). "
				"Marker and ruler tracks can be exported; "
				"tempo, signature, arranger, transpose, chord and VCA tracks not yet: listed, also inside a listed "
				"folder, they are refused, otherwise they stay behind. Changes nothing in the project. Returns the "
				"file, the tracks that stayed behind (skipped) and the media files that are missing.",
				objectSchema(
					{{"tracks", idsSchema}, {"path", stringSchema}, {"copyMedia", booleanSchema}}, {"tracks", "path"}),
				objectSchema({{"file", stringSchema}, {"skipped", skippedSchema}, {"missing", missingSchema}},
					{"file", "skipped", "missing"}),
				false},
			[&model](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const fs::path file = fs::u8path(parameters.at("path").get<std::string>());
				Json skipped;
				const bool copyMedia = parameters.value("copyMedia", true);
				const Project archive = tracksFile(model.asSaved(), ids(parameters.at("tracks")), {}, &skipped);
				Json missing = save(archive, file, copyMedia);
				if (!copyMedia)
					model.keepUsedFiles(archive); // it refers to them where they are
				return Json{
					{"file", file.u8string()}, {"skipped", std::move(skipped)}, {"missing", std::move(missing)}};
			});
		engine.registerCommand(
			{"track.importSources", 1,
				"The tracks of a DAWproject file that track.import can import from: a track archive (track.export) or "
				"a project. Each with its id in the file, name, type, parent (the folder it is in, or 0), whether "
				"track.import can import it (importable), and the sample rates of the media files its events and its "
				"sampler's or drum machine's samples play, each once from the lowest (mediaSampleRates), as "
				"media.conform converts those at another rate than the project's (Convert Sample Rate); from top to "
				"bottom. With range {start, end} only the events that track.import brings with that range: what "
				"starts from start up to end, in samples at the project's sample rate from the file's start (Range, "
				"reference manual p. 204). With events false, as track.import without events (default true), none of "
				"the events and track versions: only the samplers' and drum machines' samples. And the file's project "
				"settings as project.get has them, to compare them with the project's (Project Settings, p. 205): "
				"name, sampleRate, frameRate and startTime. Extracts no media files.",
				objectSchema(
					{{"path", stringSchema},
						{"range", objectSchema({{"start", samplesSchema}, {"end", samplesSchema}}, {"start", "end"})},
						{"events", booleanSchema}},
					{"path"}),
				objectSchema(
					{{"tracks",
						 {{"type", "array"},
							 {"items",
								 objectSchema({{"id", idSchema}, {"name", stringSchema}, {"type", stringSchema},
												  {"parent", idSchema}, {"importable", booleanSchema},
												  {"mediaSampleRates", {{"type", "array"}, {"items", numberSchema}}}},
									 {"id", "name", "type", "parent", "importable", "mediaSampleRates"})}}},
						{"project",
							objectSchema({{"name", stringSchema}, {"sampleRate", numberSchema},
											 {"frameRate", stringSchema}, {"startTime", numberSchema}},
								{"name", "sampleRate", "frameRate", "startTime"})}},
					{"tracks", "project"}),
				true},
			[&model](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto range = rangeOf(parameters);
				CopyOptions options;
				options.events = parameters.value("events", true);
				const Project file = load(fs::u8path(parameters.at("path").get<std::string>()), false);
				std::map<ObjectId, std::set<double>> rates;
				if (range || !options.events)
				{
					// What track.import brings with the range and options: with a range the file at the project's
					// rate, as it imports it; the media files' rates stay. Without events the range changes nothing,
					// as the instruments' samples count wherever it is.
					const auto within = options.events ? range : std::nullopt;
					const Project& project = model.project();
					Project placed = file;
					if (within && placed.sampleRate != project.sampleRate)
						changeSampleRate(placed, project.sampleRate);
					std::set<ObjectId> every;
					for (const auto& [id, track] : placed.trackById)
						every.insert(id);
					place(placed, project, 0, within, every, options);
					rates = mediaSampleRatesByTrack(placed);
				}
				else
				{
					rates = mediaSampleRatesByTrack(file);
				}
				Json tracks = Json::array();
				for (const ObjectId id : file.trackOrder())
				{
					const Track& track = file.trackById.at(id);
					std::vector<double> each;
					if (const auto found = rates.find(id); found != rates.end())
						each.assign(found->second.begin(), found->second.end());
					tracks.push_back({{"id", id}, {"name", track.name}, {"type", trackTypeName(track.type)},
						{"parent", track.parent}, {"importable", importable(track.type)}, {"mediaSampleRates", each}});
				}
				return Json{{"tracks", std::move(tracks)},
					{"project",
						{{"name", file.name}, {"sampleRate", file.sampleRate},
							{"frameRate", time::frameRateName(file.setup.frameRate)},
							{"startTime", file.setup.startTime}}}};
			});
		model.addEdit(engine,
			{"track.import", 1,
				"Imports tracks from a track archive (track.export) or a project file (Import Tracks from Project and "
				"Track Archive, reference manual pp. 200-205), in one undo step: tracks (ids in the file, see "
				"track.importSources; default: every top-level track it can import), a folder with the tracks inside "
				"it that can be imported, in the file's order. They become new tracks below track in its folder or "
				"else at the bottom of the track list (Import Position for New Tracks); marker tracks go to the top "
				"level. destinations import some of tracks onto the project's tracks of their type instead "
				"(Destination Track, p. 203), each source onto one track, not one inside a listed folder: a group, "
				"effect, folder, marker or ruler track replaces the track, with the tracks inside it, which can't be "
				"destinations themselves, and takes what played or sent into it (a marker track replaced makes room "
				"for its copy within the limit of marker tracks); new tracks below a track inside it go below it "
				"instead; an audio, instrument or MIDI track gives the track its events and parts as existing says (On "
				"Import on Existing Tracks: replace replaces the track's, add adds them, version, the default, puts "
				"them into a new version, which the tracks imported onto get together), with its other versions after "
				"the track's, its settings and its automation, and the track keeps its name and buttons, all in the "
				"track's time base. The version IDs of the file become new ones, shared by the versions that shared "
				"one there, on new tracks too; the new version of a track imported onto gets the ID its source's "
				"active version has, so that the tracks imported onto get one ID when their sources played versions "
				"that shared one, and a version with the name of one of the track's gets a name of its own. events "
				"(default true) brings their events, parts, patterns, markers and track versions, settings (default "
				"true) their channel settings and inserts, automation (default true) their automation, replacing the "
				"track's; without automation, a track that events or settings are imported onto loses its automation "
				"(p. 204). position (Import Position) puts the events where they were in the file's timecode "
				"(absolute, the default: moved by the difference of the project start times), as far from the project "
				"start as from the file's (relative), or as far from the cursor (cursor); refused if they would start "
				"before the project start. range {start, end} imports only what starts from start up to end, in "
				"samples at the project's sample rate from the file's start (Range). "
				"The project's length grows to the end of what is imported, up to 24 hours (p. 204). The buttons "
				"(mute, solo, listen, monitor, record enable) of new tracks are off and automation reads, as these "
				"states aren't imported (p. 200). Routing between the imported tracks stays; sends and outputs to "
				"child destinations follow their copied parents; existing children match by parent, name, format and "
				"mapping. Replacing a parent merges matching children, keeping the existing child and its settings. "
				"Remapped recording inputs that would make a routing loop refuse the import without changing the "
				"project. Other channel routes use tracks the project had with the same name and type; hardware "
				"outputs use busses with the same name, or the main output. Linear positions from another sample "
				"rate are rescaled to keep their time, as project.set does; faders, send levels and volume automation "
				"above the project's fader top come down to it. Clips come into the pool's top folder, a drum "
				"machine pad's into the folder Drum Machine, unless the project has the same clip already, as after "
				"importing the file before: then the tracks share it, and "
				"clips of the file that are the same become one; media files the project has, at the same path or "
				"with the same audio, are shared too. Media files embedded in the file are extracted next to "
				"it, as project.load does; media.prepareArchive and media.conform with the media it returns copy and "
				"convert them into the project folder (Media Files, p. 205). Tempo, signature, arranger, transpose, "
				"chord and VCA tracks can't be imported yet: listed, also inside a listed folder, they are refused, "
				"otherwise they stay behind. Emits the events of what changed, as redoing it would. Returns the new "
				"tracks, also those that replace tracks, the tracks of the file that stayed behind (skipped), from top "
				"to bottom, and the media files it added (media).",
				objectSchema(
					{{"path", stringSchema}, {"tracks", idsSchema}, {"track", idSchema}, {"events", booleanSchema},
						{"settings", booleanSchema}, {"automation", booleanSchema},
						{"destinations",
							{{"type", "array"},
								{"items",
									objectSchema({{"source", idSchema}, {"track", idSchema}}, {"source", "track"})}}},
						{"existing", {{"type", "string"}, {"enum", {"replace", "add", "version"}}}},
						{"position", {{"type", "string"}, {"enum", {"absolute", "relative", "cursor"}}}},
						{"range", objectSchema({{"start", samplesSchema}, {"end", samplesSchema}}, {"start", "end"})}},
					{"path"}),
				objectSchema({{"tracks", {{"type", "array"}, {"items", idSchema}}}, {"skipped", skippedSchema},
								 {"media", {{"type", "array"}, {"items", idSchema}}}},
					{"tracks", "skipped", "media"}),
				false},
			"Import tracks",
			[&model](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto range = rangeOf(parameters);
				Project file = load(fs::u8path(parameters.at("path").get<std::string>()));
				const Json none = Json::object();
				CommandContext inner(none); // for the parts of the import, which announces what changed at the end
				if (file.sampleRate != project.sampleRate) // linear positions are in samples: keep their time
					changeSampleRate(file, project.sampleRate);
				const std::string position = parameters.value("position", "absolute");
				time::Samples offset = 0;
				if (position == "absolute")
					offset = std::llround((file.setup.startTime - project.setup.startTime) * project.sampleRate);
				else if (position == "cursor")
					offset = context.call("transport.get").at("position").get<time::Samples>();
				std::vector<ObjectId> tracks;
				std::vector<ObjectId> skipped;
				if (parameters.contains("tracks"))
					tracks = ids(parameters.at("tracks"));
				else
					for (const ObjectId id : file.tracks)
						(importable(file.trackById.at(id).type) ? tracks : skipped).push_back(id);
				const CopyOptions options{parameters.value("events", true), parameters.value("settings", true),
					parameters.value("automation", true)};
				std::set<ObjectId> brought; // the tracks of the file that are copied, as copyTracks copies them
				for (const ObjectId id : file.trackOrder())
				{
					const Track& track = file.trackById.at(id);
					if (std::find(tracks.begin(), tracks.end(), id) != tracks.end() ||
						(brought.count(track.parent) != 0 && importable(track.type)))
						brought.insert(id);
				}
				place(file, project, offset, range, brought, options);
				// A track replaced goes with the tracks inside it: none of them may be a destination, whatever the
				// order, and the new tracks go below the outermost one replaced instead of into it. A marker track
				// replaced makes room for the one that replaces it (p. 201).
				const auto merges = [](TrackType type)
				{ return type == TrackType::Audio || type == TrackType::Instrument || type == TrackType::Midi; };
				const Json destinations = parameters.value("destinations", Json::array());
				std::set<ObjectId> replaced;
				std::ptrdiff_t replacedMarkers = 0;
				for (const Json& entry : destinations)
				{
					const auto track = project.trackById.find(entry.at("track").get<ObjectId>());
					if (track != project.trackById.end() && !merges(track->second.type) &&
						replaced.insert(track->first).second && track->second.type == TrackType::Marker)
						++replacedMarkers;
				}
				const auto replacing = [&project, &replaced](ObjectId id) // the outermost replaced track id is in, or 0
				{
					ObjectId outer = 0;
					for (; id != 0; id = project.trackById.at(id).parent)
						if (replaced.count(id) != 0)
							outer = id;
					return outer;
				};
				const auto named = [&project](ObjectId id)
				{ return "track " + std::to_string(id) + " (" + project.trackById.at(id).name + ")"; };
				for (const Json& entry : destinations)
				{
					const auto track = project.trackById.find(entry.at("track").get<ObjectId>());
					if (track == project.trackById.end())
						continue; // refused below
					if (const ObjectId outer = replacing(track->second.parent); outer != 0)
						throw CommandError(
							named(track->first) + " is inside a track that another one replaces: " + named(outer));
				}
				auto [parent, index] = below(project, parameters);
				if (const ObjectId folder = replacing(parent); folder != 0)
				{
					parent = project.trackById.at(folder).parent;
					const std::vector<ObjectId>& list =
						parent == 0 ? project.tracks : project.trackById.at(parent).children;
					index = static_cast<size_t>(std::find(list.begin(), list.end(), folder) - list.begin()) + 1;
				}
				const Project before = project;
				VersionIds versionIds(project);
				Copied copied = copyTracks(file, project, tracks, options, parent, index, replacedMarkers, &versionIds);
				// The project's end moves after what the import brings (the note on Import Position, p. 204).
				std::set<ObjectId> copies;
				for (const auto& [source, copy] : copied.copies)
					copies.insert(copy);
				const double end = static_cast<double>(contentEnd(project, copies)) / project.sampleRate;
				if (end > project.setup.length)
					project.setup.length = std::min(end, g_maxProjectLength);
				Existing existing = Existing::Version;
				if (parameters.value("existing", "version") == "replace")
					existing = Existing::Replace;
				else if (parameters.value("existing", "version") == "add")
					existing = Existing::Add;
				struct Destination
				{
					ObjectId copy = 0;
					ObjectId track = 0;
					bool merge = false;
					int version = 0; // the ID the track's new version gets: its source's active version's here
				};
				const bool newVersions = options.events && existing == Existing::Version;
				std::vector<Destination> onto;
				std::vector<ObjectId> merged;
				std::set<ObjectId> sources;
				for (const Json& entry : destinations)
				{
					const auto source = entry.at("source").get<ObjectId>();
					const auto id = entry.at("track").get<ObjectId>();
					require(std::find(tracks.begin(), tracks.end(), source) != tracks.end(),
						"track " + std::to_string(source) + " of the file isn't among the tracks imported");
					const auto track = before.trackById.find(id);
					require(track != before.trackById.end(), "no track " + std::to_string(id));
					const TrackType type = file.trackById.at(source).type;
					require(track->second.type == type,
						"track " + std::to_string(id) + " is not a " + trackTypeName(type) +
							" track: tracks are imported onto tracks of their type");
					const auto twice = [id](const Destination& other) { return other.track == id; };
					require(std::none_of(onto.begin(), onto.end(), twice),
						"track " + std::to_string(id) + " is a destination twice");
					require(sources.insert(source).second,
						"track " + std::to_string(source) + " of the file is imported onto two tracks");
					const ObjectId copy = copied.copies.at(source);
					require(std::find(copied.tracks.begin(), copied.tracks.end(), copy) != copied.tracks.end(),
						"track " + std::to_string(source) +
							" of the file is inside a folder that is imported: it comes along with the folder");
					const bool merge = merges(type);
					onto.push_back({copy, id, merge,
						merge && newVersions ? versionIds.of(file.trackById.at(source).activeVersion) : 0});
					if (merge)
						merged.push_back(id);
				}
				// The tracks imported onto get their new versions together, each with the ID its source's active
				// version has here, so that the versions that shared an ID in the file share one (p. 233): one ID when
				// the tracks played versions that shared one there.
				if (newVersions && !merged.empty())
				{
					model.runEdit("trackVersion.add", project, {{"tracks", merged}}, inner);
					for (const Destination& destination : onto)
						if (destination.merge)
						{
							Track& track = project.trackById.at(destination.track);
							track.versions.back().id = destination.version; // the new version, which is active
							track.activeVersion = destination.version;
						}
				}
				for (const Destination& destination : onto)
				{
					if (destination.merge)
					{
						copied.tracks.erase(std::find(copied.tracks.begin(), copied.tracks.end(), destination.copy));
						mergeTrack(model, project, destination.copy, destination.track, options, existing, inner);
					}
					else
					{
						replaceTrack(model, project, destination.copy, destination.track, inner);
					}
				}
				requireRecordingRoutes(project);
				model.announceChange(before, project, context);
				skipped.insert(skipped.end(), copied.skipped.begin(), copied.skipped.end());
				return Json{{"tracks", std::move(copied.tracks)}, {"skipped", describe(file, skipped)},
					{"media", std::move(copied.media)}};
			});
	}
}
