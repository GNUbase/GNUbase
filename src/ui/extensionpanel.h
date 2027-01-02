// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/engine.h"
#include "ui/displays.h"
#include "ui/enginebinding.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/ObserverPtr.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Rml
{
	class Element;
}

// The lower zone's panel with the editor of an extension (#185, docs/features/extensions.md, reference manual pp.
// 704-708).
namespace gnubase::ui
{
	// What the selection says about extensions: the clip whose editor to show, 0 for none, its extension and the
	// selected event that plays it, or 0 for none. clips are all that the editor has, that one first, and events the
	// ones that play the others.
	struct SelectedExtension
	{
		uint64_t clip = 0;
		uint64_t event = 0;
		std::vector<uint64_t> clips;
		std::vector<uint64_t> events;
		std::string plugin;
		std::string name;
	};

	// Where an editor can show: an area of the desktop, and the X11 id of the window it is in, or 0 on other systems.
	struct EditorPlace
	{
		Rect area;
		uint64_t window = 0;

		bool operator==(const EditorPlace& other) const { return area == other.area && window == other.window; }
		bool operator!=(const EditorPlace& other) const { return !(*this == other); }
	};

	// Fills an element with a toolbar: the extension's name, Add Event and Remove Event (button[control=addEvent],
	// [control=removeEvent]: while one is on, a click on an event in the project window gives it the extension or takes
	// it away) and Open in Separate Window, or Open in Lower Zone while the editor is there
	// (button[control=separateWindow]), and the Functions menu (#extension-functions-menu) of a plug-in's editor header
	// (docs/features/plugin-editor-windows.md), as far as an extension's editor has its functions: User Interface
	// Scaling and Allow Window to be Resized; and below it the area (.extension-area) that the plugin's editor covers.
	// The editor is a window of its plugin host process: the panel tells the engine where the area is on the desktop
	// (extension.placeEditor), and to put the editor off the desktop while something else shows there, when the area
	// has the class covered. On a system where an editor can't do that, it opens in a window of its own, which the
	// panel says. One editor is open at a time, that of the clip selected last that has an extension. Use it on the UI
	// thread; the binding and the strings must outlive it.
	class ExtensionPanel final : private Rml::EventListener
	{
	public:
		// area gives the desktop area of an element of the panel, or none while it doesn't show whole.
		ExtensionPanel(EngineBinding& binding, const StringTable& strings, Rml::Element& root,
			std::function<std::optional<EditorPlace>(Rml::Element& element)> area);
		~ExtensionPanel() override;
		ExtensionPanel(const ExtensionPanel&) = delete;
		ExtensionPanel& operator=(const ExtensionPanel&) = delete;
		ExtensionPanel(ExtensionPanel&&) = delete;
		ExtensionPanel& operator=(ExtensionPanel&&) = delete;

		// Shows the selection's extension; one without any leaves the editor that is open. Call it once per step.
		void update(const SelectedExtension& selected);
		// Opens the editor of the selection's extension again if the user closed it.
		void show() { m_dismissed = false; }
		// Whether an editor covers the area, which then has to follow what no event tells of, such as the order of the
		// windows.
		bool docked() const { return m_open && !m_separate && m_docks; }

		// Which of Add Event and Remove Event is on.
		enum class Mode : uint8_t
		{
			None,
			Add,
			Remove,
		};
		Mode mode() const { return m_mode; }
		// The extension that Add Event gives.
		const std::string& plugin() const { return m_shown.plugin; }

	private:
		void ProcessEvent(Rml::Event& event) override;
		void open(const SelectedExtension& selected, const EditorPlace& place);
		void failed();
		// Whether an engine event is about the editor of these clips.
		bool isShown(const engine::Event& event) const;
		void jobEnded(const engine::Json& job);
		void render();
		void showSettings();
		Rml::Element* element(const char* selector) const;

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::ObserverPtr<Rml::Element> m_root;
		std::function<std::optional<EditorPlace>(Rml::Element& element)> m_area;
		SelectedExtension m_shown;           // the extension whose editor is open or was last
		bool m_open = false;                 // the editor of m_shown is open or opening
		uint64_t m_job = 0;                  // that opens it
		uint64_t m_openings = 0;             // counts the editors asked for
		bool m_dismissed = false;            // it closed or couldn't open: it stays closed while the clip is selected
		bool m_separate = false;             // the editor is in a window of its own
		bool m_docks = true;                 // an editor can be in the panel, as far as known
		std::optional<EditorPlace> m_placed; // where the editor is in the panel
		Mode m_mode = Mode::None;
		engine::Json m_scales;        // the user settings plugins.editorScale
		engine::Json m_resizeAllowed; // and plugins.allowWindowResize, by plugin id
		std::vector<Subscription> m_subscriptions;
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // for answers that come after it went
	};
}
