// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/poolpanel.h"

#include "platform/log.h"
#include "ui/infoline.h"
#include "ui/localization.h"
#include "ui/stringtable.h"
#include "ui/widgets.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <utility>

namespace gnubase::ui
{
	using engine::Json;

	namespace
	{
		// The toolbar's buttons and what they send: an engine command, or a UI command through run.
		struct Button
		{
			const char* id;
			const char* label;
			const char* command;
			bool ui;
		};

		// The strings of the toolbar's buttons, which are their commands' names too where a message tells of one.
		constexpr Button g_buttons[] = {
			{"pool-import", "pool.import", "pool.import", true},
			{"pool-new-folder", "pool.newFolder", "poolFolder.add", false},
			{"pool-remove-unused", "pool.removeUnusedMedia", "pool.removeUnusedMedia", true},
			{"pool-find-missing", "pool.findMissing", "pool.findMissing", true},
			{"pool-remove-missing", "pool.removeMissing", "media.removeMissing", false},
			{"pool-conform", "pool.conform", "media.conform", false},
		};

		constexpr Rml::EventId g_events[] = {Rml::EventId::Click, Rml::EventId::Dblclick, Rml::EventId::Change,
			Rml::EventId::Mousedown, Rml::EventId::Mouseup, Rml::EventId::Dragstart, Rml::EventId::Dragend,
			Rml::EventId::Keydown};

		// The rows of the pool's own folders, which can't be renamed or removed (reference manual p. 740).
		constexpr const char* g_audioFolder = "f0";
		constexpr const char* g_trashFolder = "t0";

		constexpr const char* g_columns[] = {"used", "status", "info", "path"};

		// The View/Attributes menu's columns (reference manual pp. 417, 741) and whether each shows by default: as in
		// the reference, the Key column only once Root Key turns it on.
		struct Attribute
		{
			const char* column;
			const char* label;
			bool shown;
		};

		constexpr Attribute g_attributes[] = {{"used", "pool.columnUsed", true}, {"status", "pool.columnStatus", true},
			{"key", "pool.attributeRootKey", false}, {"info", "pool.columnInfo", true},
			{"path", "pool.columnPath", true}};

		std::string encode(const std::string& text)
		{
			return Rml::StringUtilities::EncodeRml(text);
		}

		void setText(Rml::Element& cell, const std::string& text)
		{
			const std::string rml = encode(text);
			if (cell.GetInnerRML() != rml)
				cell.SetInnerRML(rml);
		}

		// E.g. "44.1 kHz, Stereo, 1.500 s", in the words of the table (pool.info).
		std::string info(const Json& clip, const StringTable& strings)
		{
			std::ostringstream rate;
			rate << std::setprecision(4) << clip.at("sampleRate").get<double>() / 1000.0;
			const int channels = clip.at("channels").get<int>();
			std::string format;
			if (channels == 1)
				format = strings.text("pool.infoMono");
			else if (channels == 2)
				format = strings.text("pool.infoStereo");
			else
				format = strings.plural("pool.infoChannels", static_cast<uint64_t>(channels));
			const double seconds =
				static_cast<double>(clip.at("length").get<int64_t>()) / clip.at("sampleRate").get<double>();
			std::ostringstream length;
			length << std::fixed << std::setprecision(3) << seconds;
			return strings.text("pool.info", {{"rate", rate.str()}, {"format", format}, {"seconds", length.str()}});
		}

		// A size in megabytes without the unit, e.g. "1.50".
		std::string megabyteNumber(uint64_t bytes)
		{
			std::ostringstream text;
			text << std::fixed << std::setprecision(2) << static_cast<double>(bytes) / (1024.0 * 1024.0);
			return text.str();
		}

		// The same in a dialog's words (pool.megabytes).
		std::string megabytes(const StringTable& strings, uint64_t bytes)
		{
			return strings.text("pool.megabytes", {{"size", megabyteNumber(bytes)}});
		}

		// The value of the row an element is in, or empty.
		std::string rowValue(Rml::Element* element)
		{
			for (; element != nullptr && element->GetTagName() != "listview"; element = element->GetParentNode())
				if (element->GetTagName() == "listitem")
					return element->GetAttribute<Rml::String>("value", "");
			return {};
		}

		// Whether an element is in a row's name field or Key list.
		bool inField(const Rml::Element* element)
		{
			for (; element != nullptr && element->GetTagName() != "listitem"; element = element->GetParentNode())
				if (element->GetTagName() == "input" || element->GetTagName() == "select")
					return true;
			return false;
		}

		// The Status column: Missing, or External for a file outside the project folder.
		std::string status(const Json& clip, const StringTable& strings)
		{
			if (clip.at("missing").get<bool>())
				return strings.text("pool.statusMissing");
			return clip.at("external").get<bool>() ? strings.text("pool.statusExternal") : "";
		}

		uint64_t idOf(const std::string& value)
		{
			return value.size() > 1 ? std::stoull(value.substr(1)) : 0;
		}

		// "1 clip", "2 clips": a counted noun of the table, such as pool.clips.
		std::string counted(const StringTable& strings, const char* id, size_t count)
		{
			return strings.plural(id, count);
		}

		// The counted nouns of a list, joined as English joins them: "1 clip, 2 files and 1 folder".
		std::string joined(const StringTable& strings, const std::vector<std::string>& parts)
		{
			std::string text;
			for (size_t i = 0; i < parts.size(); ++i)
			{
				if (i > 0)
					text += strings.text(i + 1 == parts.size() ? "pool.listAnd" : "pool.listComma");
				text += parts[i];
			}
			return text;
		}

		// What the toolbar and the Media menu call what a pool command does: the id of its message, or the command
		// itself for one the panel doesn't know.
		std::string actionOf(const std::string& command)
		{
			if (command == "media.prepareArchive")
				return "pool.archiveTitle";
			if (command == "media.cleanup")
				return "pool.cleanupTitle";
			if (command == "pool.remove")
				return "common.delete";
			if (command == "pool.trash")
				return "pool.moveToTrash";
			if (command == "pool.removeUnused")
				return "pool.removeUnusedMedia";
			if (command == "media.emptyTrash")
				return "pool.emptyTrashTitle";
			for (const Button& button : g_buttons)
				if (command == button.command)
					return button.label;
			return command;
		}

		// Names in the order the user reads them: ASCII letters in either case alike.
		bool beforeByName(const Json* a, const Json* b)
		{
			const auto& x = a->at("name").get_ref<const std::string&>();
			const auto& y = b->at("name").get_ref<const std::string&>();
			return std::lexicographical_compare(x.begin(), x.end(), y.begin(), y.end(), [](char l, char r)
				{ return std::tolower(static_cast<unsigned char>(l)) < std::tolower(static_cast<unsigned char>(r)); });
		}
	}

	PoolPanel::PoolPanel(
		EngineBinding& binding, const StringTable& strings, Rml::Element& element, Run run, std::function<bool()> shown)
		: m_binding(binding), m_strings(strings), m_run(std::move(run)), m_shown(std::move(shown)),
		  m_closeEvent(g_dialogCloseEvent), m_treeEvent(g_treeToggleEvent),
		  // Not after a step that changed only channels' levels and sends, such as a fader drag's (#1881): the Used
		  // column counts the clips of sampler tracks and drum pads, which other channel-only steps change, e.g. Reset
		  // Pad.
		  m_changed(binding.on("history.changed",
			  [this](const engine::Event& changed)
			  {
				  if (!m_levelSteps.levelsOnly(changed))
					  poolChanged();
			  })),
		  m_channelChanged(
			  binding.on("channel.changed", [this](const engine::Event& event) { m_levelSteps.keep(event); })),
		  m_saved(binding.on("project.saved", [this](const engine::Event&) { poolChanged(); })),
		  m_reset(binding.on("project.reset",
			  [this](const engine::Event&)
			  {
				  // The new project's clips and folders may have the ids of those selected or asked about (#2960).
				  if (auto* dialog = dynamic_cast<Rml::ElementDocument*>(m_question.get()))
					  closeDialog(*dialog, "cancel");
				  if (m_view)
					  m_view->SetAttribute("value", "");
			  })),
		  m_settings(binding.on("settings.changed",
			  [this](const engine::Event& event)
			  {
				  const Json& values = event.data.at("values");
				  if (const auto columns = values.find("ui.poolColumns"); columns != values.end())
					  showColumns(*columns);
				  if (const auto local = values.find("transport.playbackToggleLocalPreview");
					  local != values.end() && local->is_boolean())
					  m_localPreview = local->get<bool>();
			  })),
		  m_audition(binding.on("audition.changed",
			  [this](const engine::Event& event)
			  {
				  const Json& data = event.data;
				  m_auditioning = data.value("mode", std::string()) == "play";
				  m_auditionClip = m_auditioning ? data.value("clip", uint64_t{0}) : 0;
				  showAudition();
			  })),
		  m_jobProgress(binding.on("job.progress",
			  [this](const engine::Event& event)
			  {
				  const auto job = m_jobs.find(event.data.at("job").get<uint64_t>());
				  if (job == m_jobs.end())
					  return;
				  const auto percent = static_cast<int>(event.data.at("progress").get<double>() * 100.0);
				  std::string text = m_strings.text("pool.jobProgress",
					  {{"action", m_strings.text(actionOf(job->second))}, {"percent", std::to_string(percent)}});
				  if (const auto& detail = event.data.at("detail").get_ref<const std::string&>(); !detail.empty())
					  text += ", " + detail;
				  showMessage(text, false);
			  })),
		  m_jobFinished(
			  binding.on("job.finished", [this](const engine::Event& event) { jobEnded(event.data.at("job")); }))
	{
		std::string rml = R"(<div class="pool" focuszone="pool"><div class="toolbar pool-toolbar">)"
						  R"(<button id="pool-audition" class="toggle text">)" +
			encode(m_strings.text("pool.audition")) +
			R"(</button>)"
			R"(<button id="pool-attributes" menu="pool-attributes-menu" data-i18n="pool.attributes">)" +
			encode(m_strings.text("pool.attributes")) + "</button>";
		// The buttons' texts are looked up as they are built: their ids are the table's, not a literal here (#52).
		for (const Button& button : g_buttons)
			rml += std::string(R"(<button id=")") + button.id + R"(">)" + encode(m_strings.text(button.label)) +
				"</button>";
		rml += R"(</div><div class="pool-status"><div id="pool-message" class="pool-message"/>)"
			   R"(<button id="pool-stop" data-i18n="common.stop">)" +
			encode(m_strings.text("common.stop")) + "</button></div>" +
			R"(<div id="pool-info" class="pool-info"/>)"
			R"(<div class="pool-header"><span class="name" data-i18n="pool.columnMedia">)" +
			encode(m_strings.text("pool.columnMedia")) + R"(</span><span class="used" data-i18n="pool.columnUsed">)" +
			encode(m_strings.text("pool.columnUsed")) +
			R"(</span>)"
			R"(<span class="status" data-i18n="pool.columnStatus">)" +
			encode(m_strings.text("pool.columnStatus")) + R"(</span><span class="key" data-i18n="pool.columnKey">)" +
			encode(m_strings.text("pool.columnKey")) + R"(</span><span class="info" data-i18n="pool.columnInfo">)" +
			encode(m_strings.text("pool.columnInfo")) +
			R"(</span>)"
			R"(<span class="path" data-i18n="pool.columnPath">)" +
			encode(m_strings.text("pool.columnPath")) +
			R"(</span></div><listview id="pool" class="pool-list" multiple/></div>)";
		element.SetInnerRML(rml);
		Rml::Element* root = element.GetFirstChild();
		m_root = root->GetObserverPtr();
		m_view = root->GetElementById("pool")->GetObserverPtr();
		for (const Rml::EventId id : g_events)
			root->AddEventListener(id, this);
		root->AddEventListener(Rml::EventId::Blur, this, true); // blur and focus don't bubble
		root->AddEventListener(Rml::EventId::Focus, this, true);
		root->AddEventListener(g_treeToggleEvent, this);
		// The View/Attributes menu goes into the document's body, as menus must (docs/features/widgets.md).
		if (Rml::ElementDocument* document = element.GetOwnerDocument())
		{
			std::string items;
			for (const Attribute& attribute : g_attributes)
				items += std::string(R"(<menuitem type="toggle" pool-column=")") + attribute.column + R"(">)" +
					encode(m_strings.text(attribute.label)) + "</menuitem>";
			const Rml::ElementPtr holder = document->CreateElement("div");
			holder->SetInnerRML(R"(<menu id="pool-attributes-menu">)" + items + "</menu>");
			Rml::Element* menu = document->AppendChild(holder->RemoveChild(holder->GetFirstChild()));
			menu->AddEventListener(Rml::EventId::Change, this);
			m_attributes = menu->GetObserverPtr();
		}
		showColumns(Json::object());
		showAudition();
		m_binding.send("settings.get", {{"key", "ui.poolColumns"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					showColumns(result.value.at("value"));
			});
		m_binding.send("settings.get", {{"key", "transport.playbackToggleLocalPreview"}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				const Json& value = result.value.at("value");
				if (value.is_boolean())
					m_localPreview = value.get<bool>();
			});
		update();
	}

	PoolPanel::~PoolPanel()
	{
		if (m_question)
			m_question->RemoveEventListener(m_closeEvent, this);
		if (Rml::Element* menu = m_attributes.get())
		{
			menu->RemoveEventListener(Rml::EventId::Change, this);
			if (Rml::Element* parent = menu->GetParentNode())
				parent->RemoveChild(menu);
		}
		if (!m_root)
			return;
		for (const Rml::EventId id : g_events)
			m_root->RemoveEventListener(id, this);
		m_root->RemoveEventListener(Rml::EventId::Blur, this, true);
		m_root->RemoveEventListener(Rml::EventId::Focus, this, true);
		m_root->RemoveEventListener(m_treeEvent, this);
	}

	void PoolPanel::prepareArchive()
	{
		// The reference asks before it copies files from outside the project folder (reference manual p. 135). A
		// project that has none has no folder to copy into: the engine says so.
		m_binding.send("project.location", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& location)
			{
				if (alive.expired())
					return;
				if (!location.ok() || location.value.at("folder").is_null())
				{
					m_binding.send("media.prepareArchive");
					return;
				}
				m_binding.send("pool.get", Json::object(),
					[this, alive](const engine::Result& pool)
					{
						if (alive.expired() || !pool.ok())
							return;
						// Missing files can't be copied: only those that are there are asked about (#1001).
						const auto missing = pool.value.at("missingExternalFiles").get<int>();
						const auto external = pool.value.at("externalFiles").get<int>() - missing;
						if (external == 0)
							m_binding.send("media.prepareArchive");
						else
							askPrepareArchive(external, missing);
					});
			});
	}

	Rml::ElementDocument* PoolPanel::ask(const char* file, std::function<void(const std::string& result)> proceed)
	{
		if (m_question || !m_root)
			return nullptr; // asking already
		const std::string path = std::filesystem::u8path(m_root->GetOwnerDocument()->GetSourceURL())
									 .replace_filename(file)
									 .generic_u8string();
		Rml::ElementDocument* dialog = m_root->GetContext()->LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The pool can't open the dialog {}", path);
			return nullptr;
		}
		m_question = dialog->GetObserverPtr();
		m_proceed = std::move(proceed);
		dialog->AddEventListener(g_dialogCloseEvent, this);
		dialog->Show(Rml::ModalFlag::Modal);
		return dialog;
	}

	void PoolPanel::askPrepareArchive(int external, int missing)
	{
		Rml::ElementDocument* dialog =
			ask("prepare-archive.rml", [this](const std::string&) { m_binding.send("media.prepareArchive"); });
		if (dialog == nullptr)
			return;
		if (Rml::Element* message = dialog->GetElementById("prepare-archive-message"))
		{
			// Whole sentences, each counted by itself.
			const auto count = static_cast<uint64_t>(external);
			std::string text = m_strings.plural("pool.archiveExternal", count);
			if (missing != 0)
				text += " " + m_strings.plural("pool.archiveMissing", static_cast<uint64_t>(missing));
			text += " " + m_strings.plural("pool.archiveCopy", count);
			message->SetInnerRML(encode(text));
		}
	}

	void PoolPanel::cleanup()
	{
		m_binding.send("media.cleanup", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& listed)
			{
				if (alive.expired())
					return;
				if (!listed.ok())
				{
					report("media.cleanup", listed);
					return;
				}
				const Json& files = listed.value.at("files");
				if (files.empty())
				{
					showMessage(m_strings.text("pool.cleanupNothing"), false);
					return;
				}
				// Removing files from the disk can't be undone: it asks first.
				Rml::ElementDocument* dialog = ask("cleanup.rml",
					[this, files, alive](const std::string&)
					{
						m_binding.send("media.cleanup", {{"files", files}},
							[this, alive](const engine::Result& removed)
							{
								if (!alive.expired())
									report("media.cleanup", removed);
							});
					});
				if (dialog == nullptr)
					return;
				if (Rml::Element* message = dialog->GetElementById("cleanup-message"))
					message->SetInnerRML(encode(m_strings.plural("pool.cleanupQuestion", files.size(),
						{{"size", megabytes(m_strings, listed.value.at("size").get<uint64_t>())}})));
				std::string rml;
				const Json& sizes = listed.value.at("sizes");
				for (size_t i = 0; i < files.size(); ++i)
					rml += R"(<div class="cleanup-file"><span class="path" data-i18n-user="">)" +
						encode(files[i].get<std::string>()) + R"(</span><span class="size">)" +
						encode(megabytes(m_strings, sizes[i].get<uint64_t>())) + "</span></div>";
				if (Rml::Element* list = dialog->GetElementById("cleanup-files"))
					list->SetInnerRML(rml);
			});
	}

	void PoolPanel::removeUnused()
	{
		m_binding.send("pool.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& pool)
			{
				if (alive.expired() || !pool.ok())
					return;
				std::set<uint64_t> clips;
				for (const Json& clip : pool.value.at("clips"))
					if (clip.at("used") == 0 && !clip.at("trash").get<bool>())
						clips.insert(clip.at("id").get<uint64_t>());
				if (clips.empty())
				{
					m_binding.send("pool.removeUnused"); // it says that there are none
					return;
				}
				Rml::ElementDocument* dialog = ask("remove-clips.rml",
					[this, clips, alive](const std::string& result)
					{
						if (result != "trash")
						{
							m_binding.send("pool.removeUnused");
							return;
						}
						m_binding.send("pool.trash", {{"clips", clips}},
							[this, alive](const engine::Result& moved)
							{
								if (!alive.expired())
									report("pool.trash", moved);
							});
					});
				if (dialog == nullptr)
					return;
				if (Rml::Element* message = dialog->GetElementById("remove-clips-message"))
					message->SetInnerRML(encode(m_strings.plural("pool.removeUnusedQuestion", clips.size())));
			});
	}

	void PoolPanel::emptyTrash()
	{
		m_binding.send("media.emptyTrash", {{"dryRun", true}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& listed)
			{
				if (alive.expired())
					return;
				if (!listed.ok())
				{
					report("media.emptyTrash", listed);
					return;
				}
				const Json& clips = listed.value.at("clips");
				if (clips.empty())
				{
					showMessage(
						m_strings.text(listed.value.at("kept").empty() ? "pool.trashEmpty" : "pool.trashUsed"), false);
					return;
				}
				// Only the clips it shows: what another client moves there meanwhile stays.
				Rml::ElementDocument* dialog = ask("empty-trash.rml",
					[this, clips, alive](const std::string&)
					{
						m_binding.send("media.emptyTrash", {{"clips", clips}},
							[this, alive](const engine::Result& emptied)
							{
								if (!alive.expired())
									report("media.emptyTrash", emptied);
							});
					});
				if (dialog == nullptr)
					return;
				const Json& files = listed.value.at("files");
				if (Rml::Element* message = dialog->GetElementById("empty-trash-message"))
					message->SetInnerRML(encode(m_strings.plural("pool.emptyTrashQuestion", files.size(),
						{{"size", megabytes(m_strings, listed.value.at("size").get<uint64_t>())}})));
				std::string rml;
				for (const Json& file : files)
					rml += R"(<div data-i18n-user="">)" + encode(file.get<std::string>()) + "</div>";
				if (Rml::Element* list = dialog->GetElementById("empty-trash-files"))
					list->SetInnerRML(rml);
			});
	}

	void PoolPanel::ProcessEvent(Rml::Event& event)
	{
		if (event.GetType() == g_dialogCloseEvent && m_question && event.GetCurrentElement() == m_question.get())
		{
			m_question->RemoveEventListener(g_dialogCloseEvent, this);
			m_question.reset();
			const std::function<void(const std::string&)> proceed = std::move(m_proceed);
			m_proceed = nullptr;
			const auto result = event.GetParameter<Rml::String>("result", "");
			if (!result.empty() && result != "cancel" && proceed)
				proceed(result);
			return;
		}
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		const bool field = target->GetTagName() == "input";
		if (event == Rml::EventId::Keydown)
		{
			const auto key = static_cast<Rml::Input::KeyIdentifier>(event.GetParameter<int>("key_identifier", 0));
			const bool ctrl = event.GetParameter("ctrl_key", 0) != 0 || event.GetParameter("meta_key", 0) != 0;
			const bool modified =
				ctrl || event.GetParameter("alt_key", 0) != 0 || event.GetParameter("shift_key", 0) != 0;
			const std::string tag = target->GetTagName();
			if (key == Rml::Input::KI_SPACE && m_localPreview && !modified && tag != "input" && tag != "select" &&
				tag != "button" && !selectedClips().empty())
			{
				event.StopPropagation();
				toggleAudition();
			}
			return;
		}
		if (event == Rml::EventId::Click && target->GetTagName() == "button")
		{
			const std::string id = target->GetId();
			if (id == "pool-stop")
				stop();
			else if (id == "pool-audition")
				toggleAudition();
			for (const Button& button : g_buttons)
				if (id == button.id)
				{
					if (button.ui)
						m_run(button.command);
					else if (id == "pool-new-folder")
						addFolder();
					else
						m_binding.send(button.command);
				}
		}
		else if (event == Rml::EventId::Change && target->HasAttribute("pool-column"))
		{
			setColumn(target->GetAttribute<Rml::String>("pool-column", ""), event.GetParameter("value", true));
		}
		else if (event == Rml::EventId::Change && target->GetAttribute<Rml::String>("field", "") == "rootKey")
		{
			setKey(rowValue(target), event.GetParameter<Rml::String>("value", ""));
		}
		else if (event == Rml::EventId::Focus && target->GetAttribute<Rml::String>("field", "") == "rootKey")
		{
			fillKey(*target); // the Key column's list gets its choices once it is used
		}
		else if (field && (event == Rml::EventId::Blur || event.GetParameter<bool>("linebreak", false)))
		{
			rename(*target);
		}
		else if (event == g_treeToggleEvent)
		{
			const auto value = event.GetParameter<Rml::String>("value", "");
			if (event.GetParameter<bool>("expanded", true))
				m_collapsed.erase(value);
			else
				m_collapsed.insert(value);
		}
		else if (event == Rml::EventId::Dblclick)
		{
			const std::string value = rowValue(target);
			if (inField(target) || value.empty() || value[0] != 'c' || !m_clipOpen)
				return;
			if (!m_clipOpen(idOf(value)))
				showMessage(m_strings.text("pool.openUnused"), false);
		}
		else if (event == Rml::EventId::Mousedown)
		{
			// Clips dragged onto a folder: the selected ones if the mouse went down on one of them, not on its name.
			m_dragged.clear();
			m_pressed = target->GetObserverPtr();
			const std::string value = field ? std::string() : rowValue(target);
			if (value.empty() || value[0] != 'c')
				return;
			const std::vector<std::string> selected = selection();
			if (std::find(selected.begin(), selected.end(), value) == selected.end())
				m_dragged = {value};
			else
				std::copy_if(selected.begin(), selected.end(), std::back_inserter(m_dragged),
					[](const std::string& one) { return one[0] == 'c'; });
		}
		else if (event == Rml::EventId::Mouseup)
		{
			// The panel doesn't hear a button let go outside it: the drag goes on only while what the mouse went down
			// on is still :active, which RmlUi clears when the button goes up.
			const std::string value = rowValue(target);
			if (!m_dragged.empty() && m_pressed && m_pressed->IsPseudoClassSet("active") && !value.empty() &&
				value[0] != 'c')
				drop(value);
			m_dragged.clear();
		}
		else if (event == Rml::EventId::Dragstart)
		{
			m_draggedClips.clear();
			for (const std::string& value : m_dragged)
				if (value.size() > 1 && value[0] == 'c')
					m_draggedClips.push_back(idOf(value));
		}
		else if (event == Rml::EventId::Dragend)
		{
			if (!m_draggedClips.empty() && m_clipDrop)
				m_clipDrop(m_draggedClips, event.GetParameter<float>("mouse_x", 0.0F),
					event.GetParameter<float>("mouse_y", 0.0F), event.GetParameter<int>("shift_key", 0) != 0);
			m_draggedClips.clear();
		}
	}

	void PoolPanel::update()
	{
		if (m_stale && m_shown())
			request();
	}

	void PoolPanel::poolChanged()
	{
		m_stale = true;
		update();
	}

	void PoolPanel::report(const std::string& command, const engine::Result& result)
	{
		if (!result.ok())
		{
			showMessage(m_strings.text("pool.actionFailed",
							{{"action", m_strings.text(actionOf(command))}, {"error", result.error}}),
				true);
			return;
		}
		const Json& value = result.value;
		if (value.contains("job"))
		{
			// The job's events tell how it goes on. It may have ended before its command's result came: job.get tells.
			const auto id = value.at("job").at("id").get<uint64_t>();
			m_jobs[id] = command;
			showRunning();
			showMessage(m_strings.text("pool.actionRunning", {{"action", m_strings.text(actionOf(command))}}), false);
			m_binding.send("job.get", {{"job", id}},
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& state)
				{
					if (!alive.expired() && state.ok() && state.value.at("job").at("state") != "running")
						jobEnded(state.value.at("job"));
				});
			return;
		}
		std::string text;
		if (command == "pool.removeUnused")
		{
			text = m_strings.text("pool.removedFromPool",
				{{"items",
					joined(m_strings,
						{counted(m_strings, "pool.clips", value.at("clips").size()),
							counted(m_strings, "pool.files", value.at("media").size())})}});
		}
		else if (command == "pool.trash")
		{
			text = m_strings.plural("pool.trashed", value.at("clips").size());
			if (const size_t events = value.at("events").size(); events > 0)
				text += " " + m_strings.plural("pool.trashedEvents", events);
		}
		else if (command == "media.emptyTrash")
		{
			text = m_strings.plural("pool.trashEmptied", value.at("files").size(),
				{{"size", megabytes(m_strings, value.at("size").get<uint64_t>())}});
			const Json& failed = value.at("failed");
			std::string names;
			for (const Json& file : failed)
				names += (names.empty() ? "" : ", ") + file.get<std::string>();
			if (!failed.empty())
				text += " " + m_strings.text("pool.trashFailed", {{"files", names}});
			showMessage(text, !failed.empty());
			return;
		}
		else if (command == "pool.remove")
		{
			std::vector<std::string> parts;
			for (const auto& [key, id] : {std::pair{"clips", "pool.clips"}, std::pair{"media", "pool.files"},
					 std::pair{"folders", "pool.folders"}})
				if (const size_t count = value.at(key).size(); count > 0)
					parts.push_back(counted(m_strings, id, count));
			text = value.at("events").empty()
				? m_strings.text("pool.removedFromPool", {{"items", joined(m_strings, parts)}})
				: m_strings.text("pool.removedFromProject",
					  {{"items", joined(m_strings, parts)},
						  {"events", counted(m_strings, "pool.events", value.at("events").size())}});
		}
		else if (command == "media.removeMissing")
		{
			text = m_strings.text("pool.removedMissing",
				{{"media", counted(m_strings, "pool.missingFiles", value.at("media").size())},
					{"clips", counted(m_strings, "pool.clips", value.at("clips").size())},
					{"events", counted(m_strings, "pool.events", value.at("events").size())}});
		}
		else if (command == "media.conform")
		{
			text = m_strings.text(
				"pool.conformed", {{"files", counted(m_strings, "pool.files", value.at("media").size())}});
		}
		else if (command == "media.prepareArchive")
		{
			const size_t missing = value.at("missing").size();
			text =
				m_strings.text("pool.copied", {{"files", counted(m_strings, "pool.files", value.at("copied").size())}});
			if (missing > 0)
				text += "; " + m_strings.plural("pool.copiedMissing", missing);
			// Media files and tracks whose freeze file or picture changed meanwhile keep what they have now.
			for (const auto& [key, id] :
				{std::pair{"changed", "pool.copiedChanged"}, std::pair{"changedTracks", "pool.copiedChangedTracks"}})
				if (const size_t changed = value.at(key).size(); changed > 0)
					text += "; " + m_strings.plural(id, changed);
			text += ".";
		}
		else if (command == "media.cleanup")
		{
			text = m_strings.text("pool.cleanedUp",
				{{"files", counted(m_strings, "pool.files", value.at("files").size())},
					{"size", megabytes(m_strings, value.at("size").get<uint64_t>())}});
			const Json& failed = value.at("failed");
			std::vector<std::string> names;
			for (const Json& file : failed)
				names.push_back(file.get<std::string>());
			if (!failed.empty())
				text += "; " + m_strings.text("pool.cleanupFailed", {{"files", joined(m_strings, names)}});
			showMessage(text + ".", !failed.empty());
			return;
		}
		showMessage(text, false);
	}

	void PoolPanel::jobEnded(const Json& job)
	{
		const auto found = m_jobs.find(job.at("id").get<uint64_t>());
		if (found == m_jobs.end())
			return;
		const std::string command = found->second;
		m_jobs.erase(found);
		showRunning();
		const Json& state = job.at("state");
		if (state == "done")
			report(command, {0, job.at("result"), {}});
		else if (state == "cancelled")
			showMessage(m_strings.text("pool.actionCancelled", {{"action", m_strings.text(actionOf(command))}}), false);
		else if (const Json& error = job.at("error"); error.is_string())
			report(command, {0, nullptr, error.get<std::string>()});
	}

	void PoolPanel::stop()
	{
		// A job may end before its job.cancel comes: nothing to say then.
		for (const auto& [id, command] : m_jobs)
			m_binding.send("job.cancel", {{"job", id}}, [](const engine::Result&) {});
	}

	void PoolPanel::showRunning()
	{
		if (const Rml::Element* line = m_root ? m_root->GetElementById("pool-message") : nullptr)
			line->GetParentNode()->SetClass("running", !m_jobs.empty());
	}

	void PoolPanel::showMessage(const std::string& text, bool error)
	{
		Rml::Element* line = m_root ? m_root->GetElementById("pool-message") : nullptr;
		if (line == nullptr)
			return;
		setText(*line, text);
		line->SetClass("error", error);
		if (Rml::Context* context = line->GetContext())
			context->RequestNextUpdate(0);
	}

	void PoolPanel::send(const char* actionId, const std::string& command, const Json& parameters)
	{
		m_binding.send(command, parameters,
			[this, action = std::string(actionId), alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired())
					showMessage(result.ok() ? std::string()
											: m_strings.text("pool.actionFailed",
												  {{"action", m_strings.text(action)}, {"error", result.error}}),
						!result.ok());
			});
	}

	std::string PoolPanel::analysisClips() const
	{
		std::string clips;
		for (const std::string& value : selection())
			if (value.front() == 'c')
				clips += value.substr(1) + " ";
		return clips;
	}

	std::vector<uint64_t> PoolPanel::selectedClips() const
	{
		std::vector<uint64_t> clips;
		for (const std::string& value : selection())
			if (value.size() > 1 && value[0] == 'c')
				clips.push_back(idOf(value));
		return clips;
	}

	bool PoolPanel::canRemove() const
	{
		const std::vector<std::string> selected = selection();
		return std::any_of(selected.begin(), selected.end(),
			[](const std::string& value) { return value != g_audioFolder && value != g_trashFolder; });
	}

	void PoolPanel::removeSelected()
	{
		if (!canRemove())
			return;
		std::set<uint64_t> clips;
		std::set<uint64_t> folders;
		for (const std::string& value : selection())
			if (value != g_audioFolder && value != g_trashFolder)
				(value[0] == 'c' ? clips : folders).insert(idOf(value));
		remove(clips, folders, false);
	}

	void PoolPanel::remove(const std::set<uint64_t>& clips, const std::set<uint64_t>& folders, bool toTrash)
	{
		int events = 0;
		bool played = false; // by a sampler track or drum pad: the engine refuses that and says which
		bool trashed = true; // they are in the Trash already
		for (const Json& clip : m_pool.value("clips", Json::array()))
			if (clips.count(clip.at("id").get<uint64_t>()) != 0)
			{
				events += clip.at("audioEvents").get<int>();
				played = played || clip.at("used") > clip.at("audioEvents");
				trashed = trashed && clip.at("trash").get<bool>();
			}
		const auto send = [this, clips, folders](const std::string& command, bool withEvents)
		{
			m_binding.send(command, {{"clips", clips}, {"folders", folders}, {"withEvents", withEvents}},
				[this, command, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired())
						report(command, result);
				});
		};
		// The drag into the Trash answered already where unused clips go, and there is nothing to ask about folders.
		if (played || (events == 0 && (toTrash || trashed)))
		{
			send(toTrash ? "pool.trash" : "pool.remove", false);
			return;
		}
		Rml::ElementDocument* dialog =
			ask("remove-clips.rml", [send, withEvents = events > 0](const std::string& result)
				{ send(result == "trash" ? "pool.trash" : "pool.remove", withEvents); });
		if (dialog == nullptr)
			return;
		if (Rml::Element* button = dialog->GetElementById("remove-clips-remove"); toTrash && button != nullptr)
			button->GetParentNode()->RemoveChild(button);
		if (Rml::Element* message = dialog->GetElementById("remove-clips-message"))
			message->SetInnerRML(
				encode(events > 0 ? m_strings.plural("pool.removeQuestion", static_cast<uint64_t>(events))
								  : m_strings.plural("pool.removeClipsQuestion", clips.size())));
	}

	void PoolPanel::reveal(std::vector<uint64_t> clips)
	{
		m_reveal = std::move(clips);
		poolChanged(); // the pool may not have been read yet, or not since the clips came
	}

	void PoolPanel::showRevealed()
	{
		if (m_reveal.empty() || !m_view)
			return;
		std::map<uint64_t, uint64_t> parents;
		for (const Json& folder : m_pool.at("folders"))
			parents[folder.at("id").get<uint64_t>()] = folder.at("parent").get<uint64_t>();
		std::string value;
		for (const Json& clip : m_pool.at("clips"))
		{
			const auto id = clip.at("id").get<uint64_t>();
			if (std::find(m_reveal.begin(), m_reveal.end(), id) == m_reveal.end())
				continue;
			value += (value.empty() ? "c" : ",c") + std::to_string(id);
			if (clip.at("trash").get<bool>())
			{
				m_collapsed.erase(g_trashFolder);
				continue;
			}
			for (auto folder = clip.at("folder").get<uint64_t>(); folder != 0; folder = parents.at(folder))
				m_collapsed.erase("f" + std::to_string(folder));
			m_collapsed.erase(g_audioFolder);
		}
		m_reveal.clear();
		Rml::Element* first = nullptr;
		for (size_t i = 0; i < m_values.size(); ++i)
		{
			Rml::Element* row = m_view->GetChild(static_cast<int>(i));
			if (m_values[i][0] != 'c' && m_collapsed.count(m_values[i]) == 0 && !row->HasAttribute("expanded"))
				row->SetAttribute("expanded", "");
			if (first == nullptr && m_values[i] == value.substr(0, value.find(',')))
				first = row;
		}
		m_view->SetAttribute("value", value);
		if (first != nullptr)
		{
			m_view->GetOwnerDocument()->UpdateDocument(); // the rows that unfolding shows need their places
			first->ScrollIntoView(Rml::ScrollAlignment::Nearest);
		}
	}

	std::vector<std::string> PoolPanel::selection() const
	{
		std::vector<std::string> values;
		if (!m_view)
			return values;
		// The view keeps the values of rows that went (docs/features/widgets.md): clips and folders that aren't there
		// any more aren't selected.
		const std::set<std::string> shown(m_values.begin(), m_values.end());
		std::istringstream list(m_view->GetAttribute<Rml::String>("value", ""));
		for (std::string value; std::getline(list, value, ',');)
			if (shown.count(value) != 0)
				values.push_back(value);
		return values;
	}

	void PoolPanel::request()
	{
		m_stale = false;
		m_binding.send("pool.get", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					show(result.value);
			});
	}

	namespace
	{
		struct Row
		{
			std::string value; // "f<id>" for a folder, "c<id>" for a clip; "f0" is the Audio, "t0" the Trash folder
			int level = 0;
			std::string name;
			std::string used;
			std::string status;
			std::string info;
			std::string path;
			bool missing = false;
			std::string key;      // a clip's root key (pool.get rootKey)
			bool differ = false;  // its audio events' root keys differ (rootKeysDiffer)
			bool keyable = false; // audio events play it, which keep its key (audioEvents)
		};

		// The Key column's choices (reference manual p. 417): all of them while the list has the focus, else only the
		// one it shows, so that a pool of thousands of clips doesn't hold 13 options for each (#1644). Differing root
		// keys show empty.
		widgets::Options keyOptions(const std::string& key, bool differ, bool all)
		{
			const widgets::Options& keys = rootKeyOptions(differ);
			if (all)
				return keys;
			const std::string value = differ ? g_differentRootKeys : key;
			const auto shown =
				std::find_if(keys.begin(), keys.end(), [&value](const auto& option) { return option.first == value; });
			return shown == keys.end() ? widgets::Options() : widgets::Options{*shown};
		}

		// What the Key column shows for a clip of pool.get.
		std::string keyValue(const Json& clip)
		{
			return clip.value("rootKeysDiffer", false) ? g_differentRootKeys : clip.value("rootKey", std::string());
		}

		// The tree's rows: the Audio folder, then in each folder its folders and its clips, and the Trash folder with
		// its clips.
		std::vector<Row> rows(const Json& pool, const StringTable& strings)
		{
			// Folders first, then clips, each by name.
			std::multimap<uint64_t, const Json*> folders;
			std::multimap<uint64_t, const Json*> clips;
			for (const Json& folder : pool.at("folders"))
				folders.emplace(folder.at("parent").get<uint64_t>(), &folder);
			std::vector<const Json*> trash;
			for (const Json& clip : pool.at("clips"))
				if (clip.at("trash").get<bool>())
					trash.push_back(&clip);
				else
					clips.emplace(clip.at("folder").get<uint64_t>(), &clip);
			std::stable_sort(trash.begin(), trash.end(), beforeByName);
			const auto sorted = [](const std::multimap<uint64_t, const Json*>& from, uint64_t parent)
			{
				const auto [first, last] = from.equal_range(parent);
				std::vector<const Json*> items;
				for (auto item = first; item != last; ++item)
					items.push_back(item->second);
				std::stable_sort(items.begin(), items.end(), beforeByName);
				return items;
			};
			std::vector<Row> result;
			result.push_back(
				{g_audioFolder, 0, strings.text("pool.folderAudio"), "", "", "", "", false, "", false, false});
			const auto addClip = [&result, &strings](const Json& clip, int level)
			{
				const int used = clip.at("used").get<int>();
				result.push_back({"c" + std::to_string(clip.at("id").get<uint64_t>()), level,
					clip.at("name").get<std::string>(), used == 0 ? "" : std::to_string(used), status(clip, strings),
					info(clip, strings), clip.at("path").get<std::string>(), clip.at("missing").get<bool>(),
					clip.value("rootKey", std::string()), clip.value("rootKeysDiffer", false),
					clip.value("audioEvents", 0) > 0});
			};
			const std::function<void(uint64_t, int)> add = [&](uint64_t parent, int level)
			{
				for (const Json* folder : sorted(folders, parent))
				{
					const auto id = folder->at("id").get<uint64_t>();
					result.push_back({"f" + std::to_string(id), level, folder->at("name").get<std::string>(), "", "",
						"", "", false, "", false, false});
					add(id, level + 1);
				}
				for (const Json* clip : sorted(clips, parent))
					addClip(*clip, level);
			};
			add(0, 1);
			result.push_back(
				{g_trashFolder, 0, strings.text("pool.folderTrash"), "", "", "", "", false, "", false, false});
			for (const Json* clip : trash)
				addClip(*clip, 1);
			return result;
		}
	}

	void PoolPanel::show(const Json& pool)
	{
		Rml::Element* view = m_view.get();
		if (view == nullptr)
			return;
		m_pool = pool;
		const std::vector<Row> all = rows(pool, m_strings);
		std::vector<std::string> values;
		values.reserve(all.size());
		for (const Row& row : all)
			values.push_back(row.value);
		// A clip can go into a folder without another place in the list.
		bool changed = values != m_values;
		for (size_t i = 0; i < all.size() && !changed; ++i)
			changed = view->GetChild(static_cast<int>(i))->GetAttribute<int>("level", 0) != all[i].level;
		if (changed)
		{
			std::string rml;
			for (const Row& row : all)
			{
				const bool folder = row.value[0] != 'c';
				rml += R"(<listitem value=")" + row.value + R"(" level=")" + std::to_string(row.level) + '"' +
					(folder && m_collapsed.count(row.value) == 0 ? " expanded" : "") + R"( class=")" +
					(folder ? "folder" : "clip") + R"("><span class="name">)" +
					(row.value == g_audioFolder || row.value == g_trashFolder ? encode(row.name)
																			  : R"(<input type="text"/>)") +
					R"(</span><span class="used"/><span class="status"/><span class="key" data-i18n-user="">)" +
					(folder ? ""
							: R"(<select field="rootKey" title=")" + encode(m_strings.text("pool.attributeRootKey")) +
								R"("/>)") +
					R"(</span><span class="info"/><span class="path" data-i18n-user=""/></listitem>)";
			}
			view->SetInnerRML(rml);
			m_values = std::move(values);
		}
		for (size_t i = 0; i < all.size(); ++i)
		{
			Rml::Element* row = view->GetChild(static_cast<int>(i));
			const Row& data = all[i];
			row->SetClass("missing", data.missing);
			row->SetClass("unused", data.value[0] == 'c' && data.used.empty());
			const Rml::Element* name = row->QuerySelector("span.name");
			// What the user is typing stays until it is sent.
			if (Rml::Element* field = name->GetFirstChild();
				field != nullptr && field->GetTagName() == "input" && !field->IsPseudoClassSet("focus"))
				field->SetAttribute("value", data.name);
			// The Key column (reference manual p. 417): the root key the clip's events share. A clip that no audio
			// event plays has nowhere to keep one (#1644).
			if (Rml::Element* key = row->QuerySelector("select[field=rootKey]"))
			{
				if (key->HasAttribute("disabled") == data.keyable)
				{
					if (data.keyable)
						key->RemoveAttribute("disabled");
					else
						key->SetAttribute("disabled", "");
				}
				widgets::fill(*key, keyOptions(data.key, data.differ, key->IsPseudoClassSet("focus")),
					data.differ ? std::string(g_differentRootKeys) : data.key);
				widgets::markUserOptions(*key); // a root key is the user's data
			}
			const std::string texts[] = {data.used, data.status, data.info, data.path};
			for (size_t column = 0; column < std::size(g_columns); ++column)
				setText(*row->QuerySelector(std::string("span.") + g_columns[column]), texts[column]);
		}
		if (Rml::Element* line = m_root ? m_root->GetElementById("pool-info") : nullptr)
		{
			// Each label comes from the table, which the audit checks, and the number after it from localizedRml, in
			// a span marked as the user's data, which a translation leaves as it is.
			const auto span = [this](const char* kind, const char* id, const std::string& value)
			{
				return std::string(R"(<span class=")") + kind + R"(">)" +
					localizedRml(m_strings, id, {{"count", value}}) + "</span>";
			};
			const std::string rml =
				span("audio-files", "pool.infoAudioFiles", std::to_string(pool.at("audioFiles").get<int>())) +
				span("used-files", "pool.infoUsedFiles", std::to_string(pool.at("usedFiles").get<int>())) +
				span("total-size", "pool.infoTotalSize", megabytes(m_strings, pool.at("totalSize").get<uint64_t>())) +
				span("external-files", "pool.infoExternalFiles", std::to_string(pool.at("externalFiles").get<int>())) +
				span("missing-files", "pool.infoMissingFiles", std::to_string(pool.at("missingFiles").get<int>()));
			if (line->GetInnerRML() != rml)
				line->SetInnerRML(rml);
		}
		showRevealed();
		// Answers arrive outside input handling: ask the window to update and draw.
		if (Rml::Context* context = view->GetContext())
			context->RequestNextUpdate(0);
	}

	void PoolPanel::rename(Rml::Element& field)
	{
		const std::string value = rowValue(&field);
		if (value.size() < 2)
			return;
		const auto name = field.GetAttribute<Rml::String>("value", "");
		const bool folder = value[0] == 'f';
		const uint64_t id = idOf(value);
		for (const Json& item : m_pool.value(folder ? "folders" : "clips", Json::array()))
		{
			if (item.at("id").get<uint64_t>() != id)
				continue;
			const auto& current = item.at("name").get_ref<const std::string&>();
			if (name.empty()) // a name typed away keeps the old one
				field.SetAttribute("value", current);
			else if (name != current)
				send("common.rename", folder ? "poolFolder.set" : "clip.set",
					{{folder ? "folder" : "clip", id}, {"name", name}});
		}
	}

	void PoolPanel::setKey(const std::string& row, const std::string& key)
	{
		if (row.size() < 2 || row[0] != 'c' || key == g_differentRootKeys)
			return;
		const uint64_t id = idOf(row);
		for (const Json& clip : m_pool.value("clips", Json::array()))
			if (clip.at("id").get<uint64_t>() == id && keyValue(clip) != key)
				send("pool.attributeRootKey", "clip.set", {{"clip", id}, {"rootKey", key}});
	}

	void PoolPanel::fillKey(Rml::Element& list)
	{
		const std::string row = rowValue(&list);
		const uint64_t id = idOf(row);
		for (const Json& clip : m_pool.value("clips", Json::array()))
			if (row.size() > 1 && row[0] == 'c' && clip.at("id").get<uint64_t>() == id)
				widgets::fill(list,
					keyOptions(clip.value("rootKey", std::string()), clip.value("rootKeysDiffer", false), true),
					keyValue(clip));
	}

	void PoolPanel::toggleAudition()
	{
		const std::vector<uint64_t> clips = selectedClips();
		if (clips.empty())
			return;
		const uint64_t clip = clips.front();
		if (m_auditioning && m_auditionClip == clip)
		{
			m_binding.send("audition.stop", Json::object(),
				[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
				{
					if (!alive.expired() && !result.ok())
						showMessage(m_strings.text("pool.auditionFailed", {{"error", result.error}}), true);
				});
			return;
		}
		int64_t length = 0;
		bool found = false;
		for (const Json& each : m_pool.value("clips", Json::array()))
			if (each.at("id").get<uint64_t>() == clip)
			{
				length = each.value("length", int64_t{0});
				found = true;
				break;
			}
		if (!found)
			return;
		Json parameters = {{"clip", clip}, {"position", 0}};
		if (length > 0)
			parameters["end"] = length;
		m_binding.send("audition.start", std::move(parameters),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && !result.ok())
					showMessage(m_strings.text("pool.auditionFailed", {{"error", result.error}}), true);
			});
	}

	void PoolPanel::showAudition()
	{
		if (Rml::Element* button = m_root ? m_root->GetElementById("pool-audition") : nullptr)
			button->SetClass("checked", m_auditioning);
	}

	void PoolPanel::showColumns(const Json& columns)
	{
		m_columns = Json::object();
		for (const Attribute& attribute : g_attributes)
		{
			const bool shown = columns.is_object() ? columns.value(attribute.column, attribute.shown) : attribute.shown;
			m_columns[attribute.column] = shown;
			if (m_root)
				m_root->SetClass(std::string("hide-") + attribute.column, !shown);
			Rml::Element* item = m_attributes
				? m_attributes->QuerySelector(std::string("[pool-column=") + attribute.column + "]")
				: nullptr;
			if (item != nullptr && item->HasAttribute("checked") != shown)
			{
				if (shown)
					item->SetAttribute("checked", "");
				else
					item->RemoveAttribute("checked");
			}
		}
		// Changes from other clients arrive outside input handling: ask the window to update and draw.
		if (Rml::Context* context = m_root ? m_root->GetContext() : nullptr)
			context->RequestNextUpdate(0);
	}

	void PoolPanel::setColumn(const std::string& column, bool shown)
	{
		Json columns = m_columns;
		columns[column] = shown;
		showColumns(columns);
		m_binding.send("settings.set", {{"key", "ui.poolColumns"}, {"value", m_columns}});
	}

	void PoolPanel::drop(const std::string& folder)
	{
		if (folder == g_trashFolder)
		{
			// Clips in it already stay.
			std::set<uint64_t> clips;
			for (const Json& clip : m_pool.value("clips", Json::array()))
				if (const auto id = clip.at("id").get<uint64_t>(); !clip.at("trash").get<bool>() &&
					std::find(m_dragged.begin(), m_dragged.end(), "c" + std::to_string(id)) != m_dragged.end())
					clips.insert(id);
			if (!clips.empty())
				remove(clips, {}, true);
			return;
		}
		const uint64_t target = idOf(folder);
		Json commands = Json::array();
		for (const std::string& clip : m_dragged)
			commands.push_back({{"command", "clip.set"},
				{"parameters", {{"clip", idOf(clip)}, {"folder", target}, {"trash", false}}}});
		if (commands.size() == 1)
			send("menu.edit.move", "clip.set", commands[0].at("parameters"));
		else
			send("menu.edit.move", "history.transaction",
				{{"description", m_strings.text("undo.moveClips")}, {"commands", commands}});
	}

	void PoolPanel::addFolder()
	{
		// Inside the selected folder, or the folder of the selected clip.
		uint64_t parent = 0;
		const std::vector<std::string> selected = selection();
		if (!selected.empty() && selected[0][0] == 'f')
			parent = idOf(selected[0]);
		else if (!selected.empty())
			for (const Json& clip : m_pool.value("clips", Json::array()))
				if (clip.at("id").get<uint64_t>() == idOf(selected[0]))
					parent = clip.at("folder").get<uint64_t>();
		send("pool.newFolder", "poolFolder.add", {{"parent", parent}});
	}
}
