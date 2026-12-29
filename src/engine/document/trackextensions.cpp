// SPDX-License-Identifier: GPL-3.0-or-later
// Extensions of whole audio tracks (#185, docs/features/extensions.md, reference manual pp. 706-707): every event of
// the track has the track's extension, also those that come later. An extension that nobody edited yet plays the audio
// as it is, so giving it to a clip renders nothing: its state is empty until its plugin's first edit.
#include "engine/document/extensions.h"
#include "engine/document/offlineprocessing.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/plugins/pluginmanager.h"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		Track& audioTrackOf(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("track").get<ObjectId>();
			const auto found = project.trackById.find(id);
			require(found != project.trackById.end(), "no track " + std::to_string(id));
			require(found->second.type == TrackType::Audio, "only audio tracks have an extension");
			return found->second;
		}

		// The clips that the track's events play, each with those events, also those of its inactive versions; the
		// events of audio parts are ignored (p. 706).
		std::map<ObjectId, std::vector<ObjectId>> clipsOn(const Project& project, ObjectId track)
		{
			std::map<ObjectId, std::vector<ObjectId>> clips;
			forEveryAudioEvent(project,
				[&](const AudioEvent& event)
				{
					if (event.track == track && event.part == 0)
						clips[event.clip].push_back(event.id);
				});
			return clips;
		}

		std::string pluginOf(const OfflineProcess& extension)
		{
			return Json::parse(extension.settings).at("plugin").get<std::string>();
		}

		bool unedited(const OfflineProcess& extension)
		{
			return Json::parse(extension.settings).at("state").get_ref<const std::string&>().empty();
		}

		// Whether the clip has an extension that the track's new one takes away: another plugin replaces every one, and
		// none only takes the one the track had, as an event's own other extension stays (p. 707).
		bool loses(const Clip& clip, const Track& track, const std::string& plugin)
		{
			const OfflineProcess* old = extensionOf(clip);
			return old != nullptr &&
				(plugin.empty() ? pluginOf(*old) == track.extension.plugin : pluginOf(*old) != plugin);
		}

		bool playsProcesses(const Clip& clip)
		{
			return std::any_of(clip.processes.begin(), clip.processes.end(),
				[](const OfflineProcess& process) { return !process.bypass && process.type != g_extensionProcess; });
		}

		// Changes the clip for these events of a track: in a new version of it if others play it too.
		void changeClip(Project& project, CommandContext& context, ObjectId id, const std::vector<ObjectId>& events,
			const std::function<void(Clip& clip)>& change)
		{
			Clip clip = project.clips.at(id);
			const bool newVersion = clipUsers(project, id) > events.size();
			if (newVersion)
			{
				clip.id = project.newId();
				for (ClipRegion& region : clip.regions)
					region.id = project.newId();
				std::map<ObjectId, ObjectId> changedIds;
				for (OfflineProcess& process : clip.processes)
				{
					const ObjectId old = process.id;
					process.id = project.newId();
					changedIds[old] = process.id;
				}
				for (OfflineProcess& process : clip.processes)
					remapOfflinePositions(process, changedIds);
			}
			change(clip);
			project.clips[clip.id] = clip;
			context.emit(newVersion ? "clip.added" : "clip.changed", {{"clip", toJson(project, clip)}});
			if (!newVersion)
				return;
			forEveryEventAndPart(
				project,
				[&](AudioEvent& event, bool plays)
				{
					if (std::find(events.begin(), events.end(), event.id) == events.end())
						return;
					event.clip = clip.id;
					if (plays)
						context.emit("audioEvent.changed", {{"event", toJson(event)}});
				},
				[](const auto&, bool) {}, [](const auto&, bool) {});
		}

		// Takes the clip's extension away. played is the file its other processes make, or 0 if the clip plays that.
		void dropExtension(Project& project, Clip& clip, ObjectId played)
		{
			clip.processes.pop_back();
			if (played == 0)
				played = playsProcesses(clip) ? clip.media : clip.sourceMedia;
			if (played != clip.media)
				project.replacedMedia.insert(clip.media);
			clip.media = played;
			if (clip.processes.empty())
				clip.sourceMedia = 0;
		}

		void addExtension(Project& project, Clip& clip, const TrackExtension& extension)
		{
			if (clip.processes.empty())
				clip.sourceMedia = clip.media;
			OfflineProcess process;
			process.id = project.newId();
			process.type = g_extensionProcess;
			process.end = {static_cast<double>(project.media.at(clip.sourceMedia).length), 0, 0.0};
			process.settings =
				normalizedExtensionSettings({{"plugin", extension.plugin}, {"name", extension.name}}).dump();
			clip.processes.push_back(std::move(process));
		}

		void setTrackExtension(Project& project, CommandContext& context, Track& track, TrackExtension extension)
		{
			track.extension = std::move(extension);
			context.emit("track.changed", {{"track", toJson(track)}});
			extendTrackClips(project, context);
		}

		// The end of extension.setTrack's job: rendered has the files of the clips whose other processes were
		// rendered again without the extension.
		Json applyTrack(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			require(context.internal(), "only a job can apply a track's extension");
			require(context.call("project.revision").at("revision") == parameters.at("revision"),
				"project changed meanwhile; set the extension again");
			Track& track = audioTrackOf(project, parameters);
			std::map<ObjectId, ObjectId> files;
			for (const Json& each : parameters.at("rendered"))
			{
				const Json& file = each.at("file");
				const MediaFile media{project.newId(), file.at("path").get<std::string>(),
					file.at("sampleRate").get<double>(), file.at("channels").get<int>(),
					file.at("length").get<time::Samples>(), std::nullopt};
				const auto clip = each.at("clip").get<ObjectId>();
				// A conform can have rounded them differently, and the events lie on the frames they have.
				require(media.length == project.media.at(project.clips.at(clip).media).length,
					"without its extension clip " + project.clips.at(clip).name + " has another length");
				project.media[media.id] = media;
				context.emit("media.added", {{"media", toJson(media)}});
				files[clip] = media.id;
			}
			TrackExtension extension{
				parameters.at("plugin").get<std::string>(), parameters.at("name").get<std::string>()};
			for (const auto& [id, events] : clipsOn(project, track.id))
				if (loses(project.clips.at(id), track, extension.plugin))
				{
					const auto file = files.find(id);
					changeClip(project, context, id, events,
						[&](Clip& clip) { dropExtension(project, clip, file != files.end() ? file->second : 0); });
				}
			setTrackExtension(project, context, track, std::move(extension));
			return {{"track", toJson(track)}};
		}
	}

	bool hasTrackExtension(const Project& project, const AudioEvent& event)
	{
		return event.part == 0 && !project.trackById.at(event.track).extension.plugin.empty();
	}

	void requireOwnExtension(const Project& project, const Clip& clip, ObjectId only)
	{
		const OfflineProcess* extension = extensionOf(clip);
		if (extension == nullptr)
			return;
		const std::string plugin = pluginOf(*extension);
		forEveryAudioEvent(project,
			[&](const AudioEvent& event)
			{
				if (only != 0 ? event.id != only : event.clip != clip.id)
					return;
				const Track& track = project.trackById.at(event.track);
				require(!hasTrackExtension(project, event) || track.extension.plugin != plugin,
					"the extension is that of track " + track.name + ": change it for the track (extension.setTrack)");
			});
	}

	void extendTrackClips(Project& project, CommandContext& context)
	{
		for (const auto& [id, track] : project.trackById)
			if (!track.extension.plugin.empty())
				for (const auto& [clip, events] : clipsOn(project, id))
					if (extensionOf(project.clips.at(clip)) == nullptr)
						changeClip(project, context, clip, events,
							[&project, &extension = track.extension](Clip& changed)
							{ addExtension(project, changed, extension); });
	}

	void registerTrackExtensionCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json string = {{"type", "string"}};
		const Json trackResult = objectSchema({{"track", {{"type", "object"}}}}, {"track"});

		engine.registerCommand(
			{"extension.setTrack", 1,
				"Activates an extension for an audio track, or without plugin removes it (reference manual pp. "
				"706-707). "
				"Every audio event on the track has it then, and so does each one that comes to the track later, by "
				"whatever command, in that command's undo step; the events of audio parts are ignored. An event whose "
				"clip is played elsewhere too gets a new version of the clip. The extension of a track can't be "
				"changed "
				"for single events (extension.set, extension.remove): an event dragged to another track keeps it as "
				"its own. plugin is an ARA plugin from plugins.get (its features have ara:supported). Replaces the "
				"events' other extensions; removing it takes its edits away, and the events play what their other "
				"processes make of the audio again, while an event's own other extension stays. Until its first edit "
				"in its editor (extension.openEditor) a clip "
				"plays the audio it played. Runs as a cancellable job whose result has the track, as one undo step; a "
				"change of the project meanwhile makes it fail, and a locked event or a frozen track refuses it. Emits "
				"track.changed, and clip.changed or clip.added and audioEvent.changed.",
				objectSchema({{"track", integer}, {"plugin", {{"type", "string"}, {"minLength", 1}}}}, {"track"}),
				objectSchema({{"job", Jobs::schema()}}, {"job"}), false},
			[&model, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Project& project = model.project();
				const auto id = parameters.at("track").get<ObjectId>();
				const auto found = project.trackById.find(id);
				require(found != project.trackById.end(), "no track " + std::to_string(id));
				require(found->second.type == TrackType::Audio, "only audio tracks have an extension");
				TrackExtension extension;
				if (parameters.contains("plugin"))
				{
					const Json plugin = extensionPlugin(engine, parameters.at("plugin").get<std::string>());
					extension = {plugin.at("id").get<std::string>(), plugin.at("name").get<std::string>()};
				}
				require(extension.plugin != found->second.extension.plugin,
					extension.plugin.empty() ? "the track has no extension"
											 : "the track already has the extension " + extension.name);

				struct Render
				{
					ObjectId clip = 0;
					MediaFile source;
					std::vector<OfflineProcess> stack;
					OfflineMediaMap media; // the files of its paste processes
				};
				std::vector<Render> renders;
				for (const auto& [clipId, events] : clipsOn(project, id))
				{
					const Clip& clip = project.clips.at(clipId);
					for (const ObjectId event : events)
						requireEditable(project, clip, event);
					if (!loses(clip, found->second, extension.plugin) || unedited(*extensionOf(clip)) ||
						!playsProcesses(clip))
						continue;
					renders.push_back({clipId, project.media.at(clip.sourceMedia), clip.processes,
						offlineMedia(project, clip.processes)});
					renders.back().stack.pop_back();
				}
				require(renders.empty() || !model.writeFolder().empty(),
					"there is no folder for the processed audio: save the project first");
				Json apply = {{"track", id}, {"plugin", extension.plugin}, {"name", extension.name},
					{"revision", context.call("project.revision").at("revision")}};
				return engine.startJob("extension.setTrack",
					[&engine, renders = std::move(renders), folder = model.writeFolder(), apply = std::move(apply)](
						JobContext& job) mutable
					{
						std::vector<std::string> written; // of all clips, for when it fails
						try
						{
							Json rendered = Json::array();
							for (Render& each : renders)
							{
								std::vector<std::string> files;
								struct Keep // also when the rendering throws
								{
									std::vector<std::string>& all;
									std::vector<std::string>& files;
									~Keep() { all.insert(all.end(), files.begin(), files.end()); }
								};
								const Keep keep{written, files};
								const MediaFile file =
									renderProcesses(engine, job, each.source, each.stack, folder, files, each.media);
								rendered.push_back({{"clip", each.clip},
									{"file",
										{{"path", file.path}, {"sampleRate", file.sampleRate},
											{"channels", file.channels}, {"length", file.length}}}});
							}
							apply["rendered"] = std::move(rendered);
							return job.command("extension.applyTrack", apply);
						}
						catch (...)
						{
							removeFiles(written);
							throw;
						}
					});
			});

		model.addEdit(engine,
			{"extension.applyTrack", 1,
				"Internal end of an extension.setTrack job: gives the track and its events the extension, or removes "
				"it. "
				"Engine-posted work only.",
				objectSchema({{"track", integer}, {"plugin", string}, {"name", string}, {"revision", integer},
								 {"rendered", {{"type", "array"}}}},
					{"track", "plugin", "name", "revision", "rendered"}),
				trackResult, false},
			"Track extension", [](Project& project, CommandContext& context) { return applyTrack(project, context); });

		model.addEdit(engine,
			{"extension.makeTrackPermanent", 1,
				"Makes the edits of an audio track's extension permanent (reference manual p. 707): each of its events "
				"plays the edited audio for good, with the processes before the extension, as after "
				"clip.makeProcessingPermanent, also the other events that play the same clip, and the track has no "
				"extension any more. A clip whose extension has no edits only loses the extension. One undo step. "
				"Emits "
				"track.changed and clip.changed.",
				objectSchema({{"track", integer}}, {"track"}), trackResult, false},
			"Make extension permanent",
			[](Project& project, CommandContext& context)
			{
				Track& track = audioTrackOf(project, context.parameters());
				require(!track.extension.plugin.empty(), "the track has no extension");
				for (const auto& [id, events] : clipsOn(project, track.id))
				{
					Clip& clip = project.clips.at(id);
					const OfflineProcess* extension = extensionOf(clip);
					if (extension == nullptr || pluginOf(*extension) != track.extension.plugin)
						continue; // an event's own extension stays
					if (unedited(*extension))
					{
						dropExtension(project, clip, 0);
					}
					else
					{
						for (const ObjectId pasted : offlineMediaIds(clip.processes))
							project.replacedMedia.insert(pasted);
						clip.processes.clear();
						project.replacedMedia.insert(clip.sourceMedia);
						clip.sourceMedia = 0;
					}
					context.emit("clip.changed", {{"clip", toJson(project, clip)}});
				}
				setTrackExtension(project, context, track, {});
				return Json{{"track", toJson(track)}};
			});
	}
}
