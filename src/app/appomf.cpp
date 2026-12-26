// SPDX-License-Identifier: GPL-3.0-or-later
// File > Import > OMF and File > Export > OMF in the app (#202, docs/features/omf.md, reference manual pp. 1549-1553):
// the OS's file dialogs around the dialogs import-new-project.rml, omf-import.rml and omf-export.rml, whose Lua lists
// the tracks and chooses the options.
#include "app/appui.h"
#include "platform/log.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::app
{
	using engine::Json;

	void AppUi::addOmf()
	{
		// Shows a file dialog and goes on with the file or folder chosen, unless the window is gone.
		const auto choose = [this](ui::Window& window, ui::FileDialog dialog,
								std::function<void(ui::Window&, std::filesystem::path)> then)
		{
			dialog.parent = window.id();
			m_shell.showFileDialog(dialog,
				[this, id = window.id(), then = std::move(then)](const ui::FileDialogResult& chosen)
				{
					if (!chosen.error.empty())
						logging::warning("The file dialog failed: {}", chosen.error);
					if (ui::Window* found = m_shell.find(id); found != nullptr && !chosen.files.empty())
						then(*found, chosen.files.front());
				});
		};
		const std::vector<ui::FileFilter> filters = {{"OMF files", "omf;omfi"}, {"All files", "*"}};

		m_keys.add({"file.importOmf",
			"Imports the audio tracks of an OMF file, into a new project or the open one, as the user chooses.",
			[this, choose, filters](ui::Window& window, Rml::Element* /*zone*/)
			{
				ui::FileDialog dialog;
				dialog.title = "Import OMF File";
				dialog.filters = filters;
				choose(window, dialog, [this](ui::Window& found, const std::filesystem::path& file)
					{ openDialog(found, "import-new-project.rml", {{"path", file.u8string()}}); });
			}});
		m_lua.addFunction("ui.importOmf",
			[this](const Json& parameters)
			{
				ui::Window& window = callingWindow();
				const auto open = [this, id = window.id(), path = parameters.at("path").get<std::string>()]
				{
					if (ui::Window* found = m_shell.find(id); found != nullptr)
						openDialog(*found, "omf-import.rml", {{"path", path}});
				};
				if (parameters.value("newProject", false))
					m_files.newProject(window, open);
				else
					open();
				return Json::object();
			});
		m_keys.add({"file.exportOmf", "Exports audio tracks into an OMF file, with the options of a dialog.",
			[this](ui::Window& window, Rml::Element* /*zone*/) { openDialog(window, "omf-export.rml"); }});
		m_lua.addFunction("ui.exportOmf",
			[this, choose, filters](const Json& parameters)
			{
				ui::FileDialog dialog;
				dialog.kind = ui::FileDialogKind::Save;
				dialog.title = "Export OMF File";
				dialog.filters = filters;
				dialog.location = "Export.omf";
				choose(callingWindow(), dialog,
					[this, parameters](ui::Window& window, std::filesystem::path file)
					{
						if (file.extension().empty())
							file += ".omf";
						Json command = parameters;
						command["file"] = file.u8string();
						m_binding.send("omfFile.export", std::move(command),
							[this, id = window.id()](const engine::Result& result)
							{
								if (!result.ok())
									m_files.showError(id, result.error);
							});
					});
				return Json::object();
			});
		// The export dialog's Media Destination Path.
		m_lua.addFunction("ui.chooseMediaFolder",
			[this, choose](const Json&)
			{
				ui::Window& window = callingWindow();
				for (int i = 0; i < window.context().GetNumDocuments(); ++i)
					if (Rml::Element* field = window.context().GetDocument(i)->GetElementById("omf-export-folder"))
					{
						ui::FileDialog dialog;
						dialog.kind = ui::FileDialogKind::Folder;
						dialog.title = m_strings.text("exchange.mediaPath");
						dialog.location = std::filesystem::u8path(field->GetAttribute<Rml::String>("value", ""));
						choose(window, dialog,
							[watched = field->GetObserverPtr()](ui::Window&, const std::filesystem::path& folder)
							{
								if (Rml::Element* live = watched.get(); live != nullptr)
									live->SetAttribute("value", folder.u8string());
							});
						break;
					}
				return Json::object();
			});
	}
}
