// SPDX-License-Identifier: GPL-3.0-or-later
// The note clipboard's commands (docs/features/key-editor.md, reference manual pp. 1189-1204): note.cut, note.paste
// and note.clipboard. The lane clipboard holds the notes note.copy, note.cut and range.copy copied, so that
// controller.paste pastes them as modulation and note.paste pastes them as notes.
#include "engine/midi/noteclipboard.h"

#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::midi
{
	namespace
	{
		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		MidiPart& findPart(Project& project, const Json& parameters)
		{
			const auto id = parameters.at("part").get<ObjectId>();
			const auto found = project.midiParts.find(id);
			require(found != project.midiParts.end(), "no MIDI part " + std::to_string(id));
			return found->second;
		}

		// The notes the copy names, or all of them when it names none; each must be a note of the part.
		std::vector<ObjectId> namedNotes(const MidiPart& part, const Json& copy)
		{
			std::vector<ObjectId> ids;
			if (!copy.contains("notes"))
			{
				for (const auto& entry : part.notes)
					ids.push_back(entry.first);
				return ids;
			}
			for (const Json& id : copy.at("notes"))
			{
				require(part.notes.count(id.get<ObjectId>()) != 0, "the part has no note " + id.dump());
				ids.push_back(id.get<ObjectId>());
			}
			return ids;
		}

		Json clipboardInfo(const ProjectModel& model)
		{
			int64_t notes = 0;
			int64_t controllers = 0;
			if (const auto& clipboard = model.laneClipboard())
			{
				for (const MidiPart& part : clipboard->midiParts)
					notes += static_cast<int64_t>(part.notes.size());
				controllers = static_cast<int64_t>(clipboard->controllers.size());
			}
			return {{"notes", notes}, {"controllers", controllers}};
		}
	}

	void registerNoteClipboardCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		const Json copyEntry = {{"type", "object"}, {"additionalProperties", false}, {"required", {"part"}},
			{"properties", {{"part", integer}, {"notes", ids}}}};
		const Json copiesParameters = {{"type", "object"}, {"additionalProperties", false}, {"required", {"copies"}},
			{"properties", {{"copies", {{"type", "array"}, {"items", copyEntry}}}}}};

		engine.registerCommand(
			{"note.clipboard", 1,
				"What the lane clipboard holds: notes, the notes note.copy, note.cut or range.copy copied, which "
				"note.paste pastes into a MIDI part and controller.paste pastes on a controller lane as modulation, "
				"and "
				"controllers, the controller events controller.copy and controller.cut copied. Changes nothing in the "
				"project and records no undo step.",
				{{"type", "object"}, {"additionalProperties", false}, {"properties", Json::object()}},
				{{"type", "object"}, {"required", {"notes", "controllers"}},
					{"properties", {{"notes", integer}, {"controllers", integer}}}},
				true},
			[&model](CommandContext&) { return clipboardInfo(model); });

		model.addEdit(engine,
			{"note.cut", 1,
				"Cuts notes of MIDI parts to the lane clipboard and removes them, as the key editor's Cut does: cuts "
				"each {part, notes}, the notes by id and default all of the part's, as note.copy copies them, so that "
				"note.paste pastes them as notes and controller.paste pastes them on a controller lane as modulation. "
				"One undo step however many parts. Refuses an empty selection of notes. Returns how many notes it "
				"copied and the ids of those it removed; laneClipboard.changed and note.removed announce them.",
				copiesParameters,
				{{"type", "object"}, {"required", {"notes", "removed"}},
					{"properties", {{"notes", integer}, {"removed", ids}}}},
				false},
			"Cut",
			[&model](Project& project, CommandContext& context)
			{
				LaneClipboard clipboard;
				int64_t count = 0;
				std::vector<std::pair<ObjectId, std::vector<ObjectId>>> removals;
				for (const Json& copy : context.parameters().at("copies"))
				{
					MidiPart& part = findPart(project, copy);
					MidiPart copied;
					copied.id = part.id;
					copied.track = part.track;
					copied.position = part.position;
					copied.length = part.length;
					std::vector<ObjectId> remove = namedNotes(part, copy);
					for (const ObjectId id : remove)
					{
						copied.notes[id] = part.notes.at(id);
						++count;
					}
					clipboard.midiParts.push_back(std::move(copied));
					removals.emplace_back(part.id, std::move(remove));
				}
				require(count > 0, "copies must not be empty");
				model.setLaneClipboard(std::make_shared<const LaneClipboard>(std::move(clipboard)));
				context.emit("laneClipboard.changed", {{"notes", count}});
				Json removed = Json::array();
				for (const auto& [partId, noteIds] : removals)
				{
					MidiPart& part = project.midiParts.at(partId);
					Json gone = Json::array();
					for (const ObjectId id : noteIds)
						if (part.notes.erase(id) != 0)
						{
							removed.push_back(id);
							gone.push_back(id);
						}
					if (!gone.empty())
						context.emit("note.removed", {{"part", partId}, {"notes", gone}});
				}
				return Json{{"notes", count}, {"removed", removed}};
			});

		model.addEdit(engine,
			{"note.paste", 1,
				"Pastes the notes on the lane clipboard (note.copy, note.cut or range.copy's parts) into a MIDI part, "
				"as "
				"the key editor's Paste does: part is the MIDI part, position where the earliest copied note lands in "
				"ticks from the part's start (default 0). The notes keep their distance to each other and every field "
				"but their ids and positions, coming as new notes. Refuses an empty clipboard of notes and notes that "
				"would land past the longest project's end. One undo step. Returns the notes added.",
				{{"type", "object"}, {"additionalProperties", false}, {"required", {"part"}},
					{"properties", {{"part", integer}, {"position", integer}}}},
				{{"type", "object"}, {"required", {"notes"}}, {"properties", {{"notes", {{"type", "array"}}}}}}, false},
			"Paste",
			[&model](Project& project, CommandContext& context)
			{
				const auto& clipboard = model.laneClipboard();
				require(clipboard != nullptr && !clipboard->midiParts.empty(), "the clipboard has no notes to paste");
				const Json& parameters = context.parameters();
				MidiPart& target = findPart(project, parameters);
				const int64_t position = parameters.value("position", int64_t{0});
				require(position >= 0, "position must not be negative");
				const time::Ticks longest = longestProjectTicks(project);
				require(position <= longest, "position must be at most " + std::to_string(longest));
				time::Ticks earliest = std::numeric_limits<time::Ticks>::max();
				int64_t total = 0;
				for (const MidiPart& copied : clipboard->midiParts)
				{
					const time::Ticks start = time::toTicks(copied.position, project.tempo, project.sampleRate);
					for (const auto& entry : copied.notes)
					{
						earliest = std::min(earliest, start + entry.second.position);
						++total;
					}
				}
				require(total > 0, "the clipboard has no notes to paste");
				const time::Ticks shift = static_cast<time::Ticks>(position) - earliest;
				std::vector<Note> notes;
				for (const MidiPart& copied : clipboard->midiParts)
				{
					const time::Ticks start = time::toTicks(copied.position, project.tempo, project.sampleRate);
					for (const auto& entry : copied.notes)
					{
						const Note& note = entry.second;
						Note added = note;
						added.position = start + note.position + shift;
						require(added.position >= 0, "a copied note would land before the part's start");
						require(
							added.position <= longest, "a copied note would land past the end of the longest project");
						require(added.length <= longest, "a copied note's length is past the longest project's end");
						notes.push_back(std::move(added));
					}
				}
				Json added = Json::array();
				for (Note& note : notes)
				{
					note.id = project.newId();
					added.push_back(toJson(note));
					target.notes[note.id] = std::move(note);
				}
				context.emit("note.added", {{"part", target.id}, {"notes", added}});
				return Json{{"notes", added}};
			});
	}
}
