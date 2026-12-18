// SPDX-License-Identifier: GPL-3.0-or-later
// The Click Pattern Editor (ui/clickpatterneditor.h).
#include "ui/clickpatterneditor.h"

#include "ui/localization.h"
#include "ui/stringtable.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		std::string attribute(const Rml::Element& element, const std::string& name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		void setText(Rml::Element& element, const std::string& text)
		{
			const std::string encoded = Rml::StringUtilities::EncodeRml(text);
			if (element.GetInnerRML() != encoded)
				element.SetInnerRML(encoded);
		}

		void setChecked(Rml::Element& element, bool checked)
		{
			if (checked && !element.HasAttribute("checked"))
				element.SetAttribute("checked", "");
			else if (!checked && element.HasAttribute("checked"))
				element.RemoveAttribute("checked");
		}
	}

	engine::metronome::MetronomeSettings readClickPatterns(const engine::Json& metronome)
	{
		engine::metronome::MetronomeSettings settings;
		engine::metronome::apply(settings, metronome, false);
		return settings;
	}

	std::string clickPatternText(const std::vector<uint8_t>& accents)
	{
		std::string text;
		for (const uint8_t accent : accents)
		{
			if (!text.empty())
				text += ' ';
			text += accent == 0 ? std::string("-") : std::to_string(accent);
		}
		return text;
	}

	ClickPatternEditor::ClickPatternEditor(EngineBinding& binding, const StringTable& strings)
		: m_binding(binding), m_strings(strings)
	{
		m_subscriptions.push_back(m_binding.on("metronome.patternLibraryChanged",
			[this](const engine::Event&)
			{
				if (m_dialog)
					requestLibrary();
			}));
	}

	ClickPatternEditor::~ClickPatternEditor()
	{
		close();
	}

	void ClickPatternEditor::open(Rml::ElementDocument& document, time::TimeSignature signature,
		std::optional<int64_t> bar, std::vector<int> accents)
	{
		if (m_dialog || document.GetContext() == nullptr || signature.numerator > 64)
			return;
		const auto path =
			std::filesystem::u8path(document.GetSourceURL()).replace_filename("click-pattern.rml").generic_u8string();
		Rml::ElementDocument* dialog = document.GetContext()->LoadDocument(path);
		if (dialog == nullptr)
			return;
		m_dialog = dialog->GetObserverPtr();
		m_signature = signature;
		m_bar = bar;
		m_accents = std::move(accents);
		m_presets = Json::array();
		m_gridSize = 0;
		for (const auto id : {Rml::EventId::Click, Rml::EventId::Change, Rml::EventId::Keydown})
			dialog->AddEventListener(id, this);
		show();
		requestLibrary();
		dialog->Show(Rml::ModalFlag::Modal);
	}

	void ClickPatternEditor::close()
	{
		if (!m_dialog)
			return;
		for (const auto id : {Rml::EventId::Click, Rml::EventId::Change, Rml::EventId::Keydown})
			m_dialog->RemoveEventListener(id, this);
		static_cast<Rml::ElementDocument*>(m_dialog.get())->Close();
		m_dialog = nullptr;
	}

	void ClickPatternEditor::setAccents(std::vector<int> accents)
	{
		if (!m_dialog || accents == m_accents)
			return;
		m_accents = std::move(accents);
		show();
	}

	void ClickPatternEditor::requestLibrary()
	{
		m_dialog->GetElementById("click-pattern-store")->SetAttribute("disabled", "");
		m_binding.send("metronome.patternLibrary", Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive), dialog = m_dialog](const engine::Result& result)
			{
				if (alive.expired() || !dialog || dialog.get() != m_dialog.get() || !result.ok())
					return;
				m_presets = Json::array();
				bool found = false;
				for (const Json& group : result.value.at("signatures"))
					if (group.at("numerator") == m_signature.numerator &&
						group.at("denominator") == m_signature.denominator)
					{
						m_presets = group.at("patterns");
						found = true;
					}
				if (!found)
				{
					std::vector<int> accents(static_cast<size_t>(m_signature.numerator), 2);
					accents.front() = 1;
					m_presets.push_back({{"name", "Default"}, {"accents", accents}});
				}
				show();
				m_dialog->GetElementById("click-pattern-store")->RemoveAttribute("disabled");
			});
	}

	void ClickPatternEditor::show()
	{
		if (!m_dialog)
			return;
		m_filling = true;
		const std::string signature =
			std::to_string(m_signature.numerator) + "/" + std::to_string(m_signature.denominator);
		setText(*m_dialog->GetElementById("click-pattern-heading"),
			m_bar ? m_strings.text(
						"clickPattern.headingBar", {{"signature", signature}, {"bar", std::to_string(*m_bar + 1)}})
				  : m_strings.text("clickPattern.heading", {{"signature", signature}}));
		m_dialog->GetElementById("click-pattern-count")->SetAttribute("value", std::to_string(m_accents.size()));
		widgets::Options options{{"", m_strings.text("clickPattern.userPattern")}};
		std::string selected;
		for (const Json& preset : m_presets)
		{
			const std::string name = preset.at("name").get<std::string>();
			options.emplace_back(name, name);
			if (preset.at("accents") == Json(m_accents) &&
				(selected.empty() || name == attribute(*m_dialog.get(), "stored-pattern")))
				selected = name;
		}
		Rml::Element& presetSelect = *m_dialog->GetElementById("click-pattern-preset");
		widgets::fill(presetSelect, options, selected);
		if (auto* list = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(&presetSelect))
			for (int i = 0; i < list->GetNumOptions(); ++i)
				if (Rml::Element* option = list->GetOption(i);
					option != nullptr && !option->GetAttribute<Rml::String>("value", "").empty())
					option->SetAttribute("data-i18n-user", "");
		if (m_gridSize != m_accents.size())
		{
			const auto encode = [](const std::string& text) { return Rml::StringUtilities::EncodeRml(text); };
			std::string grid = "<tr><th>" + encode(m_strings.text("clickPattern.click")) + "</th>";
			for (size_t i = 0; i < m_accents.size(); ++i)
				grid += "<th>" + std::to_string(i + 1) + "</th>";
			grid += "</tr>";
			for (const int accent : {1, 2, 3, 4, 0})
			{
				const std::string label = accent == 0
					? m_strings.text("clickPattern.mute")
					: m_strings.text("clickPattern.accent", {{"number", std::to_string(accent)}});
				grid += "<tr><th>" + encode(label) + "</th>";
				for (size_t i = 0; i < m_accents.size(); ++i)
				{
					const std::string tip = m_strings.text(
						"clickPattern.beatTip", {{"click", std::to_string(i + 1)}, {"accent", std::to_string(accent)}});
					grid += R"(<td><input type="radio" name="click-pattern-beat-)" + std::to_string(i) +
						R"(" title=")" + encode(tip) + R"(" id="click-pattern-beat-)" + std::to_string(i + 1) + "-" +
						std::to_string(accent) + R"(" click-index=")" + std::to_string(i) + R"(" accent=")" +
						std::to_string(accent) + R"("/></td>)";
				}
				grid += "</tr>";
			}
			m_dialog->GetElementById("click-pattern-grid")->SetInnerRML(grid);
			m_gridSize = m_accents.size();
		}
		Rml::ElementList buttons;
		m_dialog->QuerySelectorAll(buttons, "[click-index]");
		for (Rml::Element* button : buttons)
			setChecked(*button,
				m_accents.at(button->GetAttribute<size_t>("click-index", 0)) == button->GetAttribute<int>("accent", 0));
		m_filling = false;
	}

	void ClickPatternEditor::set(std::vector<int> accents)
	{
		m_accents = std::move(accents);
		// A signature event's own pattern changes in one undo step, as the signature track changes it (p. 322); the
		// signature's pattern for the whole project makes none.
		if (m_bar)
			send("signature.set", {{"events", {{{"bar", *m_bar}, {"clickPattern", m_accents}}}}});
		else
			send("metronome.setPattern",
				{{"numerator", m_signature.numerator}, {"denominator", m_signature.denominator},
					{"accents", m_accents}});
		show();
	}

	void ClickPatternEditor::send(const std::string& command, const Json& parameters)
	{
		m_binding.send(command, parameters,
			[this, alive = std::weak_ptr<bool>(m_alive), dialog = m_dialog,
				name = parameters.value("name", std::string())](const engine::Result& result)
			{
				if (alive.expired() || !dialog || dialog.get() != m_dialog.get())
					return;
				if (result.ok())
				{
					if (!name.empty())
					{
						const std::string rml = localizedRml(m_strings, "clickPattern.stored", {{"name", name}});
						Rml::Element& error = *dialog->GetElementById("click-pattern-error");
						if (error.GetInnerRML() != rml)
							error.SetInnerRML(rml);
					}
					return;
				}
				setText(*dialog->GetElementById("click-pattern-error"), result.error);
				if (m_onRefusal)
					m_onRefusal(); // what it edits as it is, such as while the signature track is locked
			});
	}

	void ClickPatternEditor::ProcessEvent(Rml::Event& event)
	{
		if (m_filling || !m_dialog)
			return;
		const Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		const std::string id = target->GetId();
		if ((event == Rml::EventId::Keydown && event.GetParameter<int>("key_identifier", 0) == Rml::Input::KI_ESCAPE) ||
			(event == Rml::EventId::Click && (id == "click-pattern-close" || target->GetTagName() == "body")))
		{
			close();
			return;
		}
		if (event == Rml::EventId::Click && target->HasAttribute("click-index"))
		{
			auto accents = m_accents;
			accents.at(target->GetAttribute<size_t>("click-index", 0)) = target->GetAttribute<int>("accent", 0);
			set(std::move(accents));
		}
		if (event == Rml::EventId::Change && id == "click-pattern-count")
		{
			const auto count = widgets::parse(attribute(*target, "value"));
			if (!count.has_value() || *count < 1 || *count > 64 || std::floor(*count) != *count)
			{
				setText(*m_dialog->GetElementById("click-pattern-error"), m_strings.text("clickPattern.clicksInvalid"));
				return;
			}
			auto accents = m_accents;
			accents.resize(static_cast<size_t>(*count), 2);
			setText(*m_dialog->GetElementById("click-pattern-error"), "");
			set(std::move(accents));
		}
		if (event == Rml::EventId::Change && id == "click-pattern-preset")
			for (const Json& preset : m_presets)
				if (preset.at("name") == attribute(*target, "value"))
				{
					m_dialog->SetAttribute("stored-pattern", attribute(*target, "value"));
					set(preset.at("accents").get<std::vector<int>>());
					break;
				}
		if (event == Rml::EventId::Click && id == "click-pattern-store")
		{
			std::string name = "Untitled";
			for (int index = 2; std::any_of(m_presets.begin(), m_presets.end(),
					 [&name](const Json& preset) { return preset.at("name") == name; });
				++index)
				name = "Untitled " + std::to_string(index);
			m_dialog->SetAttribute("stored-pattern", name);
			m_presets.push_back({{"name", name}, {"accents", m_accents}});
			send("metronome.savePatternPreset",
				{{"numerator", m_signature.numerator}, {"denominator", m_signature.denominator}, {"name", name},
					{"accents", m_accents}});
		}
	}
}
