// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/enginebinding.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Rml
{
	class Element;
	class ElementDocument;
	class Event;
}

namespace gnubase::ui
{
	class KeyCommands;
	class StringTable;

	// The MIDI Remote Mapping Assistant's window (#193, docs/features/controller-surfaces.md, reference manual pp.
	// 1022, 1033-1038), on the elements of resources/ui/mapping-assistant.rml: a control of the surface and a function
	// are chosen, and Apply Mapping maps them on the active mapping page. The control is the one touched on the device,
	// unless #mapping-bypass-control is on, or clicked on the surface; the function is the parameter moved anywhere in
	// the user interface, unless #mapping-bypass-function is on, picked in a context menu (pick) or chosen in the
	// functions browser (#mapping-functions). Below them the mapping page with its mappings (#mapping-list) and the
	// configuration of the selected one. Use it on the UI thread; the binding, the reads, the strings and the keys must
	// outlive it.
	class MappingAssistant final : private Rml::EventListener
	{
	public:
		MappingAssistant(EngineBinding& binding, ProjectReads& reads, const StringTable& strings,
			const KeyCommands& keys, Rml::ElementDocument& document);
		~MappingAssistant() override;
		MappingAssistant(const MappingAssistant&) = delete;
		MappingAssistant& operator=(const MappingAssistant&) = delete;
		MappingAssistant(MappingAssistant&&) = delete;
		MappingAssistant& operator=(MappingAssistant&&) = delete;

		// Shows a surface, with a control chosen unless its name is empty. Without a surface it keeps the one it has.
		void show(const std::string& surface, const std::string& control);
		// Chooses a function, a mapping's target as controllerSurface.map takes it.
		void pick(const engine::Json& target);

	private:
		struct Channel
		{
			uint64_t id = 0;
			uint64_t track = 0;
			std::string name;
			bool midi = false;
		};

		// A row of the functions browser: a category, or a function with its target.
		struct FunctionRow
		{
			std::string id; // a category's
			int level = 0;
			std::string name;
			std::string title;        // what the function does, if its name doesn't tell
			bool fixedText = false;   // the name comes from the string table
			bool placeholder = false; // for rows that aren't listed yet
			engine::Json target;      // a function's, null for a category
		};

		void ProcessEvent(Rml::Event& event) override;
		void click(Rml::Element& target);
		void run(const std::string& button);
		void doubleClick(const Rml::Element& target);
		void change(Rml::Element& target, const Rml::Event& event);
		void key(Rml::Event& event);
		void toggled(const Rml::Event& event);
		void requestList();
		void takeList(const engine::Json& list);
		void requestProject();
		void requestParameters(uint64_t channel);
		void functionTouched(const engine::Event& event);
		void controlTouched(const engine::Event& event);
		void chooseControl(const std::string& control);
		void chooseFunction(const engine::Json& target);
		// Maps the control to the function on the active page, and forgets both for the next mapping.
		void apply();
		// Gives the selected mapping other members, such as its mode.
		void configure(const engine::Json& changes);
		void sendMapping(engine::Json mapping);
		void setFocusMode(bool fixed);
		void askPageName(const std::string& renaming, const std::string& copyOf);
		void pageNamed(const Rml::Event& event);
		void send(const std::string& command, engine::Json parameters);
		void render();
		void renderChoice();
		void renderSurface();
		void renderPages();
		void renderMappings();
		void renderConfiguration();
		void renderFunctions();
		// Selects the row of the chosen function, if the browser lists it.
		void selectFunction();
		std::vector<FunctionRow> functionRows();
		void addParameters(std::vector<FunctionRow>& rows, uint64_t channel, const engine::Json& position, int level);
		// The functions with the searched text in their name, their description or a category's name around them, with
		// their categories.
		std::vector<FunctionRow> found(const std::vector<FunctionRow>& rows) const;
		void zoom(double factor);
		void message(const std::string& text);
		bool checked(const char* selector) const;
		const engine::Json* surface() const;
		// The selected mapping, or null.
		const engine::Json* selectedMapping() const;
		// The position of the track that is selected in the project window, or of the first one, among the channels.
		size_t focusedPosition() const;
		// The channel that a mapping's channel position names, null for the focused track's; 0 for none.
		uint64_t channelAt(const engine::Json& position) const;
		std::string describe(const engine::Json* mapping);
		std::string parameterName(const engine::Json& target);
		Rml::Element* find(const char* selector) const;

		EngineBinding& m_binding;
		ProjectReads& m_reads;
		const StringTable& m_strings;
		const KeyCommands& m_keys;
		Rml::ObserverPtr<Rml::Element> m_document;
		Rml::ObserverPtr<Rml::Element> m_nameDialog; // mapping-page.rml while it is open
		std::string m_renaming;                      // the page that it renames, empty for a new page
		std::string m_copyOf;                        // the page that the new page is a copy of, if any
		engine::Json m_list;                         // controllerSurface.list
		std::string m_surface;
		std::string m_control;   // the control chosen for the next mapping
		engine::Json m_function; // the function chosen for it, a mapping's target, or null
		// What the function was before a change of parameters by a command, to go back to it when the command turns out
		// to be a control's of a surface: touching a control mustn't choose what it is mapped to.
		std::optional<std::pair<engine::RequestId, engine::Json>> m_beforeTouch;
		std::string m_mapping;     // the control of the mapping selected in the list
		std::string m_mappingRows; // the list's RML
		std::string m_sort = "control";
		bool m_descending = false;
		double m_zoom = 1.0;
		bool m_showing = false; // the changes that filling lists sends aren't the user's
		// A double click chose what the clicks around it would choose again.
		bool m_doubleClicked = false;
		bool m_mappingSent = false; // a mapping is on its way, and the next ones wait, by control
		std::map<std::string, engine::Json> m_nextMappings;
		std::vector<Channel> m_channels; // the mixer's channels, by position
		uint64_t m_focusTrack = 0;
		std::map<uint64_t, engine::Json> m_parameters; // by channel
		std::set<uint64_t> m_parametersAsked;
		engine::Json m_commands; // KeyCommands::commands, read once
		std::set<std::string> m_expanded;
		std::string m_search;
		std::vector<FunctionRow> m_rows; // that the browser shows
		std::string m_functionRows;      // their RML
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
	};
}
