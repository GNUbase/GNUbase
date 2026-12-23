// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace gnubase::engine
{
	class Engine;
	class ProjectModel;
}

// The note clipboard's commands (docs/features/key-editor.md, reference manual pp. 1189-1204): note.cut, note.paste
// and note.clipboard, sharing the lane clipboard with note.copy and controller.paste.
namespace gnubase::engine::midi
{
	// Registers note.cut, note.paste and note.clipboard.
	void registerNoteClipboardCommands(ProjectModel& model, Engine& engine);
}
