// SPDX-License-Identifier: GPL-3.0-or-later
// cprFile.import: the arrangement of another application's project file, imported onto the current project. Files are
// read on the command thread, like every command; the audio thread never sees them. The import is one undo step that
// adds tracks, parts, notes and controllers through the same commands a client would send, so it emits their events.
// docs/cpr-format.md describes the format the reader is built on.
#include "engine/cpr/cpr.h"
#include "engine/document/cprconvert.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		// The name track.add takes for the type, which is the one the track types of the command surface use.
		const char* typeName(TrackType type)
		{
			switch (type)
			{
			case TrackType::Audio:
				return "audio";
			case TrackType::Instrument:
				return "instrument";
			case TrackType::Midi:
				return "midi";
			case TrackType::Folder:
				return "folder";
			default:
				break;
			}
			return "midi";
		}

		Json notesJson(const std::vector<Note>& notes)
		{
			Json result = Json::array();
			for (const Note& note : notes)
				result.push_back({{"position", note.position}, {"length", note.length}, {"pitch", note.pitch},
					{"velocity", note.velocity / g_maxVelocity},
					{"releaseVelocity", note.releaseVelocity / g_maxVelocity}, {"channel", note.channel}});
			return result;
		}

		Json controllersJson(const std::vector<Controller>& controllers)
		{
			Json result = Json::array();
			for (const Controller& controller : controllers)
			{
				// A project file has no curve type: its events arrived as steps, whatever new events make now.
				Json item = toJson(controller);
				item.erase("id");
				if (canCurve(controller.type))
				{
					item["curve"] = "step";
					item.erase("bend");
				}
				result.push_back(std::move(item));
			}
			return result;
		}
	}

	void ProjectModel::registerCprCommands(Engine& engine)
	{
		const Json boolean = {{"type", "boolean"}};
		const Json string = {{"type", "string"}};

		add(engine,
			{"cprFile.import", 1,
				"Imports the arrangement of another application's project file (.cpr) onto this project: its track "
				"list "
				"becomes tracks (folders with the tracks they hold), and every MIDI part with its notes and controller "
				"events becomes a MIDI part on the track that holds it. Audio tracks become audio tracks without their "
				"audio events, whose clips this reader does not decode; tracks of the conductor (tempo, time "
				"signature, "
				"markers, chord, transpose) get no track of their own. Unless tempo is false, the file's tempo and "
				"time "
				"signatures replace the project's (tempo changes on the tempo track, which becomes active); a locked "
				"signature track keeps its events. Parts the reader stopped inside, and events other than notes and "
				"controllers, are left out and reported in warnings. The file's mixer, plugins, markers, automation "
				"and "
				"audio are not imported. One undo step. Returns the new tracks, the new parts and the warnings.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties", {{"path", string}, {"tempo", boolean}}}, {"required", {"path"}}},
				{{"type", "object"},
					{"properties",
						{{"tracks", {{"type", "array"}}}, {"parts", {{"type", "array"}}},
							{"warnings", {{"type", "array"}}}}},
					{"required", {"tracks", "parts", "warnings"}}},
				false},
			[this](Project& project, CommandContext& context) { return importCpr(project, context); });
	}

	Json ProjectModel::importCpr(Project& project, CommandContext& context)
	{
		const Json& parameters = context.parameters();
		const std::string path = parameters.at("path").get<std::string>();
		cpr::Arrangement arrangement;
		try
		{
			arrangement = cpr::readArrangement(cpr::readFile(path));
		}
		catch (const std::exception& error)
		{
			throw CommandError(error.what());
		}
		const cprconvert::Content imported = cprconvert::convert(arrangement);

		Json warnings = Json::array();
		if (imported.incompleteParts > 0)
			warnings.push_back(std::to_string(imported.incompleteParts) +
				" parts of the file are incomplete and were left out, with the events behind the one that stopped "
				"them");
		if (imported.skippedEvents > 0)
			warnings.push_back(std::to_string(imported.skippedEvents) +
				" events of the file are neither notes nor controllers and were left out");
		if (imported.unownedParts > 0)
			warnings.push_back(
				std::to_string(imported.unownedParts) + " parts of the file are on no track of it and were left out");
		if (imported.unknownTracks > 0)
			warnings.push_back(std::to_string(imported.unknownTracks) +
				" tracks of the file are of a class this importer does not know and were left out");
		if (imported.conductorTracks > 0)
			warnings.push_back(std::to_string(imported.conductorTracks) +
				" tracks of the file hold the conductor (tempo, signatures, markers, chords) and were not imported as "
				"tracks; the tempo and signatures of the file are imported instead");

		// The new tracks, parts, notes and controllers come from the commands that make them.
		const auto run = [this, &project, &context](const std::string& command, const Json& commandParameters)
		{ return runEdit(command, project, commandParameters, context); };
		Json tracks = Json::array();
		Json parts = Json::array();
		const std::function<void(const std::vector<cprconvert::Track>&, ObjectId)> addTracks =
			[&](const std::vector<cprconvert::Track>& list, ObjectId parent)
		{
			for (const cprconvert::Track& track : list)
			{
				Json trackParameters = {{"type", typeName(track.type)}};
				if (!track.name.empty())
					trackParameters["name"] = track.name;
				if (parent != 0)
					trackParameters["parent"] = parent;
				const auto trackId = run("track.add", trackParameters).at("track").at("id").get<ObjectId>();
				tracks.push_back(trackId);
				for (const cprconvert::Part& part : track.parts)
				{
					Json partParameters = {{"track", trackId}, {"position", part.position}, {"length", part.length}};
					if (!part.name.empty())
						partParameters["name"] = part.name;
					const auto partId = run("midiPart.add", partParameters).at("part").at("id").get<ObjectId>();
					parts.push_back(partId);
					if (!part.notes.empty())
						run("note.add", {{"part", partId}, {"notes", notesJson(part.notes)}});
					if (!part.controllers.empty())
						run("controller.add", {{"part", partId}, {"controllers", controllersJson(part.controllers)}});
				}
				addTracks(track.tracks, trackId);
			}
		};
		addTracks(imported.tracks, 0);

		if (parameters.value("tempo", true))
		{
			// Tempo changes go on the tempo track and make it active; a single tempo is the tempo of the mode in use.
			if (!imported.tempo.empty())
			{
				const time::TempoMap before = project.tempo;
				bool read = false;
				try
				{
					const time::TempoMap tempo(imported.tempo);
					if (imported.tempo.size() > 1 && !project.tempoTrackActive)
					{
						project.otherTempo = project.tempo;
						project.tempoTrackActive = true;
					}
					project.tempo = tempo;
					read = true;
				}
				catch (const std::invalid_argument&)
				{
					warnings.push_back("the tempo of the file could not be read and the project's was kept");
				}
				if (read)
				{
					context.emit("project.changed", {{"name", project.name}, {"sampleRate", project.sampleRate}});
					tempoChanged(project, before, context);
				}
			}
			if (!imported.signatures.empty())
			{
				if (trackLocked(project, TrackType::Signature))
					warnings.push_back(
						"the signature track is locked, so the file's time signatures were not imported");
				else
					try
					{
						project.signatures = time::SignatureMap(imported.signatures);
					}
					catch (const std::invalid_argument&)
					{
						warnings.push_back(
							"the time signatures of the file could not be read and the project's were kept");
					}
			}
		}
		return {{"tracks", tracks}, {"parts", parts}, {"warnings", warnings}};
	}
}
