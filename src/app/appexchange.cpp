// SPDX-License-Identifier: GPL-3.0-or-later
// File > Import and File > Export of AAF files (#201, docs/features/aaf.md, reference manual pp. 1543-1547) and OMF
// files (#202, docs/features/omf.md, reference manual pp. 1549-1553): the OS's file dialogs around the documents
// import-new-project.rml, aaf-import.rml, aaf-export.rml, omf-import.rml and omf-export.rml, whose Lua lists the tracks
// and chooses the options.
#include "app/appui.h"
#include "platform/log.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::app
{
	using engine::Json;

	void AppUi::addExchangeFiles()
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
		// The names of a kind of file: in text and the Lua functions' and key commands' names, in the documents' and
		// the files' extension, and its engine commands.
		struct Kind
		{
			std::string name;   // OMF
			std::string id;     // Omf
			std::string prefix; // omf
			std::string patterns;
		};
		for (const Kind& kind : {Kind{"AAF", "Aaf", "aaf", "aaf"}, Kind{"OMF", "Omf", "omf", "omf;omfi"}})
		{
			const std::vector<ui::FileFilter> filters = {
				{m_strings.text("fileDialog.exchangeFiles", {{"kind", kind.name}}), kind.patterns}, allFilesFilter()};
			m_keys.add({"file.import" + kind.id,
				"Imports the audio tracks of an " + kind.name +
					" file, into a new project or the open one, as the user chooses.",
				[this, choose, filters, kind](ui::Window& window, Rml::Element* /*zone*/)
				{
					ui::FileDialog dialog;
					dialog.title = m_strings.text("fileDialog.importExchangeFile", {{"kind", kind.name}});
					dialog.filters = filters;
					choose(window, dialog,
						[this, kind](ui::Window& found, const std::filesystem::path& file)
						{
							openDialog(found, "import-new-project.rml", {{"path", file.u8string()}, {"kind", kind.id}});
						});
				}});
			m_lua.addFunction("ui.import" + kind.id,
				[this, kind](const Json& parameters)
				{
					ui::Window& window = callingWindow();
					const bool newProject = parameters.value("newProject", false);
					const auto open =
						[this, id = window.id(), kind, newProject, path = parameters.at("path").get<std::string>()]
					{
						std::vector<std::pair<std::string, std::string>> attributes = {{"path", path}};
						if (newProject)
							attributes.emplace_back("new-project", "");
						if (ui::Window* found = m_shell.find(id); found != nullptr)
							openDialog(*found, (kind.prefix + "-import.rml").c_str(), attributes);
					};
					if (newProject)
						m_files.newProject(window, open);
					else
						open();
					return Json::object();
				});
			m_keys.add({"file.export" + kind.id,
				"Exports audio tracks into an " + kind.name + " file, with the options of a dialog.",
				[this, kind](ui::Window& window, Rml::Element* /*zone*/)
				{ openDialog(window, (kind.prefix + "-export.rml").c_str()); }});
			m_lua.addFunction("ui.export" + kind.id,
				[this, choose, filters, kind](const Json& parameters)
				{
					ui::FileDialog dialog;
					dialog.kind = ui::FileDialogKind::Save;
					dialog.title = m_strings.text("fileDialog.exportExchangeFile", {{"kind", kind.name}});
					dialog.filters = filters;
					dialog.location = "Export." + kind.prefix;
					choose(callingWindow(), dialog,
						[this, parameters, kind](ui::Window& window, std::filesystem::path file)
						{
							if (file.extension().empty())
								file += "." + kind.prefix;
							Json command = parameters;
							command["file"] = file.u8string();
							m_binding.send(kind.prefix + "File.export", std::move(command),
								[this, id = window.id()](const engine::Result& result)
								{
									if (!result.ok())
										m_files.showError(id, result.error);
								});
						});
					return Json::object();
				});
		}
		// The export dialogs' Media Destination Path: the element whose id is field.
		m_lua.addFunction("ui.chooseMediaFolder",
			[this, choose](const Json& parameters)
			{
				ui::Window& window = callingWindow();
				const auto id = parameters.at("field").get<std::string>();
				for (int i = 0; i < window.context().GetNumDocuments(); ++i)
					if (Rml::Element* field = window.context().GetDocument(i)->GetElementById(id))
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
