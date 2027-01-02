// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/docking.h"

#include "platform/log.h"
#include "ui/cursors.h"
#include "ui/displays.h"
#include "ui/keycommands.h"
#include "ui/livereload.h"
#include "ui/stringtable.h"
#include "ui/widgets.h"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementTabSet.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/Property.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		using engine::Json;

		// The events a docking window's document gets, all but focus as they bubble up.
		constexpr std::array<Rml::EventId, 11> g_events = {Rml::EventId::Change, Rml::EventId::Click,
			Rml::EventId::Dblclick, Rml::EventId::Dragstart, Rml::EventId::Drag, Rml::EventId::Dragend,
			Rml::EventId::Dragdrop, Rml::EventId::Dragmove, Rml::EventId::Keydown, Rml::EventId::Mousedown,
			Rml::EventId::Tabchange};

		// The order in which Tab activates the zones (p. 100): the project zone, the Channel zone, then the left, lower
		// and right zones.
		constexpr std::array<const char*, 5> g_zoneOrder = {"main", "channel", "left", "lower", "right"};

		// A panel in a window of its own opens this big, in dp, centred on the primary monitor, until the user moves
		// it.
		constexpr Size g_panelWindowSize{800, 500};
		// A strip in a window of its own opens this big, in dp, centred on the primary monitor, until it has bounds.
		constexpr Size g_stripWindowSize{800, 40};
		constexpr double g_mostSize = 100000.0; // dp a zone or resizable element can have, whatever ui.layout says

		// Whether a window's title bar has Show Menu Bar in its context menu (Windows, reference manual p. 55): a strip
		// with default="title-bar" is hidden by default there, and shown elsewhere, so that the user can reach it
		// (#2092).
#ifdef _WIN32
		constexpr bool g_menuBarInTitleBar = true;
#else
		constexpr bool g_menuBarInTitleBar = false;
#endif

		// The nearest element from element up that has the attribute, or null.
		Rml::Element* closestWith(Rml::Element* element, const char* attribute)
		{
			while (element != nullptr && !element->HasAttribute(attribute))
				element = element->GetParentNode();
			return element;
		}

		// Whether a tab or a setup pane's section button that is dragged can be dropped onto the element: a tab onto a
		// tab of its own tab group, a section button onto one of its own pane.
		bool takesDrop(Rml::Element& dragged, Rml::Element* onto)
		{
			if (dragged.GetTagName() == "tab")
			{
				Rml::Element* tab = closestWith(onto, "panel");
				return tab != nullptr && tab->GetTagName() == "tab" &&
					closestWith(tab, "zone") == closestWith(&dragged, "zone");
			}
			Rml::Element* item = closestWith(onto, "setup-section");
			return item != nullptr && closestWith(item, "setup") == closestWith(&dragged, "setup");
		}

		// Whether Tab belongs to the element, as RmlUi or the widget handles it, rather than to the zones: a text
		// field or a select box, where it moves between controls (#60), and an open menu, which keeps its keys.
		bool keepsTab(const Rml::Element& element)
		{
			const Rml::String& tag = element.GetTagName();
			if (tag == "textarea" || tag == "select")
				return true;
			if (tag == "input")
			{
				const auto type = element.GetAttribute<Rml::String>("type", "text");
				return type != "checkbox" && type != "radio" && type != "range" && type != "button" && type != "submit";
			}
			for (const Rml::Element* above = &element; above != nullptr; above = above->GetParentNode())
				if (above->GetTagName() == "menu")
					return true;
			return false;
		}

		// Whether the control, which is in the zone or not, can take the keyboard focus from Tab now.
		bool usable(const Rml::Element& zone, Rml::Element& control)
		{
			return zone.Contains(&control) && control.IsVisible(true) && !control.HasAttribute("disabled");
		}

		std::string attribute(const Rml::Element& element, const char* name)
		{
			return element.GetAttribute<Rml::String>(name, "");
		}

		// Gives a movable strip's context menu the items that dock it at the window's top or bottom and, if it can,
		// float it in a window of its own (#1322), above the menu's own items and checked at place, unless it has them.
		void addDockItems(Rml::Element& menu, bool floats, const std::string& place, const StringTable& strings)
		{
			Rml::ElementDocument* document = menu.GetOwnerDocument();
			if (document == nullptr || menu.QuerySelector("menuitem[strip-place]") != nullptr)
				return;
			Rml::Element* at = menu.GetFirstChild();
			for (const auto& [where, id] : {std::pair<std::string, const char*>{"top", "docking.dockTop"},
					 {"bottom", "docking.dockBottom"}, {"floating", "docking.float"}})
			{
				if (where == "floating" && !floats)
					continue;
				Rml::ElementPtr item = document->CreateElement("menuitem");
				item->SetAttribute("type", "toggle");
				item->SetAttribute("strip-place", where);
				if (where == place)
					item->SetAttribute("checked", "");
				item->SetInnerRML(Rml::StringUtilities::EncodeRml(strings.text(id)));
				menu.InsertBefore(std::move(item), at);
			}
			menu.InsertBefore(document->CreateElement("menuseparator"), at);
		}

		// The menus that a strip's controls open (#1322): a button's menu or tool-menu attribute names one, and a menu
		// is looked for in the button's own document, so a strip's window copies the ones its content opens from its
		// docking window's document, and what those open in turn.
		void copyMenus(Rml::ElementDocument& document, Rml::ElementDocument& source, Rml::Element& root)
		{
			Rml::ElementList controls;
			root.QuerySelectorAll(controls, "[menu], [tool-menu]");
			for (const Rml::Element* control : controls)
				for (const char* name : {"menu", "tool-menu"})
				{
					const std::string id = attribute(*control, name);
					if (id.empty() || document.GetElementById(id) != nullptr)
						continue;
					const Rml::Element* menu = source.GetElementById(id);
					if (menu == nullptr)
						continue;
					Rml::ElementPtr copy = document.CreateElement(menu->GetTagName());
					for (const auto& [each, value] : menu->GetAttributes())
						copy->SetAttribute(each, value);
					copy->SetInnerRML(menu->GetInnerRML());
					copyMenus(document, source, *document.AppendChild(std::move(copy)));
				}
		}

		// The value at the path in json, or null if it isn't there.
		const Json* find(const Json& json, std::initializer_list<std::string> path)
		{
			const Json* at = &json;
			for (const std::string& key : path)
			{
				if (!at->is_object())
					return nullptr;
				const auto it = at->find(key);
				if (it == at->end())
					return nullptr;
				at = &*it;
			}
			return at;
		}

		bool contains(const std::vector<std::string>& names, const std::string& name)
		{
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		std::vector<std::string> strings(const Json* list)
		{
			std::vector<std::string> result;
			if (list != nullptr && list->is_array())
				for (const Json& item : *list)
					if (item.is_string())
						result.push_back(item.get<std::string>());
			return result;
		}

		// A set's order or hidden list to save, with the names in the saved one that aren't known, such as a section
		// only some of the set's containers have, while none of those is there: each after the name before it there.
		template <typename Known>
		std::vector<std::string> keepUnknown(std::vector<std::string> list, const Json* saved, const Known& known)
		{
			auto at = list.begin();
			for (const std::string& name : strings(saved))
			{
				if (const auto it = std::find(list.begin(), list.end(), name); it != list.end())
					at = it + 1;
				else if (!known(name))
					at = list.insert(at, name) + 1;
			}
			return list;
		}

		// Puts the container's children whose attribute the order names into that order, in the places they take, so
		// that the other children, such as a toolbar's spacer, stay where they are.
		void arrange(Rml::Element& container, const char* name, const std::vector<std::string>& order)
		{
			std::vector<Rml::Element*> places; // in the document's order
			for (int i = 0; i < container.GetNumChildren(); ++i)
				if (contains(order, attribute(*container.GetChild(i), name)))
					places.push_back(container.GetChild(i));
			std::vector<Rml::Element*> sorted;
			for (const std::string& id : order)
				std::copy_if(places.begin(), places.end(), std::back_inserter(sorted),
					[&](const Rml::Element* child) { return attribute(*child, name) == id; });
			for (std::size_t i = 0; i < sorted.size(); ++i)
			{
				if (places[i] == sorted[i])
					continue;
				// Swaps the child in this place with the one that belongs here, which is in a later place.
				const auto there =
					std::find(places.begin() + static_cast<std::ptrdiff_t>(i) + 1, places.end(), sorted[i]);
				Rml::Element* here = places[i];
				Rml::Element* after = (*there)->GetNextSibling();
				container.InsertBefore(container.RemoveChild(*there), here);
				if (after != nullptr)
					container.InsertBefore(container.RemoveChild(here), after);
				else
					container.AppendChild(container.RemoveChild(here));
				std::swap(places[i], *there);
			}
		}

		Json boundsJson(const Rect& bounds)
		{
			return {{"x", bounds.x}, {"y", bounds.y}, {"width", bounds.width}, {"height", bounds.height}};
		}

		// The bounds in a window's or a panel's entry of ui.layout, on a connected monitor, or none.
		std::optional<Rect> savedBounds(const Json* entry, Size size, const std::vector<Display>& displays)
		{
			const Json* bounds = entry != nullptr ? find(*entry, {"bounds"}) : nullptr;
			if (bounds == nullptr || !bounds->is_object())
				return std::nullopt;
			const Json* monitor = find(*entry, {"monitor"});
			const Rect rect{bounds->value("x", 0), bounds->value("y", 0), bounds->value("width", size.width),
				bounds->value("height", size.height)};
			return restore(rect,
				monitor != nullptr && monitor->is_string() ? monitor->get<std::string>() : std::string(), displays);
		}

		// Puts the bounds and their monitor's name into a window's or a panel's entry of ui.layout; whether that
		// changed it.
		bool keepBounds(Json& entry, const Rect& bounds, const std::vector<Display>& displays)
		{
			if (!entry.is_object())
				entry = Json::object();
			const Display* display = displayOf(bounds, displays);
			const Json monitor = display != nullptr ? display->name : std::string();
			const Json rect = boundsJson(bounds);
			if (entry.value("bounds", Json()) == rect && entry.value("monitor", Json()) == monitor)
				return false;
			entry["bounds"] = rect;
			entry["monitor"] = monitor;
			return true;
		}
	}

	Docking::Docking(engine::Engine& engine, EngineBinding& binding, Shell& shell, const StringTable& strings,
		std::filesystem::path panelWindow, bool hiddenWindows)
		: m_binding(binding), m_shell(shell), m_strings(strings), m_panelWindow(std::move(panelWindow)),
		  m_hiddenWindows(hiddenWindows), m_reloadEvent(g_documentReloadEvent), m_closeEvent(g_dialogCloseEvent),
		  m_sectionsEvent(g_sectionsAddedEvent), m_menuOpenEvent(g_menuOpenEvent)
	{
		const engine::Result layout = engine::Client(engine).call("settings.get", {{"key", "ui.layout"}});
		if (layout.ok() && layout.value.at("value").is_object())
			m_layout = layout.value.at("value");
		const engine::Result presets = engine::Client(engine).call("settings.get", {{"key", "ui.setupPresets"}});
		if (presets.ok() && presets.value.at("value").is_object())
			m_presets = presets.value.at("value");

		// Another client's change, or a workspace's (workspace.activate); the docking system's own come back as they
		// were sent.
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				const Json& values = event.data.at("values");
				if (const auto presets = values.find("ui.setupPresets");
					presets != values.end() && presets->is_object() && *presets != m_presets)
				{
					m_presets = *presets;
					apply(); // the setup panes' lists of presets
				}
				const auto layout = values.find("ui.layout");
				if (layout == values.end() || !layout->is_object() || m_saves.count(event.request) != 0)
					return;
				if (*layout != m_layout)
				{
					m_layout = *layout;
					apply();
				}
				applyWindows(); // also a workspace's layout that is the same, whose windows the user closed since
				// A layout of its own that is on its way may reach the engine after this one: this one comes last.
				if (!m_saves.empty())
					save();
			}));
		m_shell.onCloseRequest(
			[this](Window& window)
			{
				saveWindows();                    // its bounds as the user left them, also those of the last moment
				later([this] { saveWindows(); }); // and once the shell closed it, that it is closed
				for (auto& [id, shown] : m_shown)
					if (shown.window == window.id())
					{
						setFloating(id, false);
						return;
					}
				// A floating strip's window closed: the strip docks where it was docked before.
				for (auto& [id, shown] : m_stripShown)
					if (shown.window == window.id())
						if (const Strip* info = strip(id))
						{
							const auto docked = m_stripDocked.find(info->window + "/" + id);
							setStripPlace(info->window, id,
								docked != m_stripDocked.end() ? docked->second : defaultStripPlace(info->window, id));
							return;
						}
			});
		// Whenever a window's context updates to draw it, or for a screenshot: the window's size, the UI scale, a label
		// the engine binding changed or the shown sections may have changed the room. The layout is the draw's own.
		m_shell.afterUpdate([this, alive = std::weak_ptr<bool>(m_alive)](Window& window)
			{ return !alive.expired() && fitSections(window.context()); });
		// Windows the user moved, resized, opened or closed: kept for when they open again, and for workspaces.
		m_shell.every(std::chrono::milliseconds(500),
			[this, alive = std::weak_ptr<bool>(m_alive)]
			{
				if (!alive.expired())
					saveWindows();
			});
	}

	Docking::~Docking()
	{
		m_shell.onCloseRequest({});
		if (Rml::Element* dialog = m_presetDialog.get())
			dialog->RemoveEventListener(m_closeEvent, this);
		for (auto& [name, attached] : m_windows)
			if (Rml::Element* document = attached.document.get())
				listen(*document, false);
		for (auto& [id, shown] : m_shown)
		{
			shown.content.reset();
			if (Rml::Element* document = shown.document.get())
				listen(*document, false);
		}
		for (auto& [id, shown] : m_stripShown)
		{
			shown.content.reset();
			if (Rml::Element* document = shown.document.get())
				listen(*document, false);
		}
	}

	void Docking::listen(Rml::Element& document, bool on)
	{
		for (const Rml::EventId id : g_events)
			if (on)
				document.AddEventListener(id, this);
			else
				document.RemoveEventListener(id, this);
		if (on)
		{
			document.AddEventListener(Rml::EventId::Focus, this, true);
			document.AddEventListener(m_reloadEvent, this);
			document.AddEventListener(m_sectionsEvent, this);
			document.AddEventListener(m_menuOpenEvent, this);
		}
		else
		{
			document.RemoveEventListener(Rml::EventId::Focus, this, true);
			document.RemoveEventListener(m_reloadEvent, this);
			document.RemoveEventListener(m_sectionsEvent, this);
			document.RemoveEventListener(m_menuOpenEvent, this);
		}
	}

	void Docking::add(Panel panel)
	{
		if (this->panel(panel.id) != nullptr)
			throw std::invalid_argument("there is a panel " + panel.id + " already");
		m_panels.push_back(std::move(panel));
		for (auto& [name, attached] : m_windows)
			makeMenus(name, attached);
		apply();
	}

	void Docking::addStrip(Strip strip)
	{
		if (this->strip(strip.id) != nullptr)
			throw std::invalid_argument("there is a strip " + strip.id + " already");
		m_strips.push_back(std::move(strip));
		apply();
	}

	void Docking::attach(const std::string& name, Rml::ElementDocument& document)
	{
		Attached& attached = m_windows[name];
		if (Rml::Element* old = attached.document.get())
			listen(*old, false);
		attached = Attached{document.GetObserverPtr(), {}, {}, {}, {}, {}, {}};
		for (Rml::Element* strip : elements(document, "[strip]"))
			attached.strips.push_back(strip->GetObserverPtr());
		for (Rml::Element* container : elements(document, "[fit=room]"))
			attached.fits.push_back(container->GetObserverPtr());
		SizeNames& names = m_sizeNames[name];
		names = SizeNames{};
		for (Rml::Element* zone : elements(document, "[zone]"))
		{
			const std::string zoneName = attribute(*zone, "zone");
			names.zones.insert(zoneName);
			if (zoneName != "main" && zone->QuerySelector("tabset") == nullptr)
			{
				Rml::Element* tabset = zone->AppendChild(document.CreateElement("tabset"));
				tabset->SetAttribute("contextmenu", "tab-menu-" + zoneName);
			}
			if (zone->QuerySelector(".zone-frame") == nullptr)
				zone->AppendChild(document.CreateElement("div"))->SetClass("zone-frame", true);
		}
		for (const Rml::Element* sized : elements(document, "[resizable]"))
			names.resizables.insert(attribute(*sized, "resizable"));
		// Each strip's default place, from where it is in the document: above the zones "top", below them "bottom".
		if (const Rml::Element* zones = document.QuerySelector(".zones"))
			for (const Rml::Element* strip : elements(document, "[strip]"))
			{
				bool top = false;
				for (const Rml::Element* child = zones->GetParentNode()->GetFirstChild(); child != nullptr;
					child = child->GetNextSibling())
				{
					if (child == strip)
					{
						top = true;
						break;
					}
					if (child == zones)
						break;
				}
				attached.stripDefaults[attribute(*strip, "strip")] = top ? "top" : "bottom";
			}
		makeMenus(name, attached);
		listen(document, true);
		document.UpdateDocument(); // for the flex directions that tell a zone's size from its height
		applyWindow(name, attached);
		applyStrips(true); // a strip that ui.layout has floating from the last session opens in its window
	}

	std::vector<Rml::Element*> Docking::elements(Rml::Element& root, const std::string& selector)
	{
		Rml::ElementList found;
		root.QuerySelectorAll(found, selector);
		return {found.begin(), found.end()};
	}

	std::vector<Rml::Element*> Docking::elementsWith(Rml::Element& root, const char* name)
	{
		std::vector<Rml::Element*> result;
		if (root.HasAttribute(name))
			result.push_back(&root);
		const std::vector<Rml::Element*> found = elements(root, "[" + std::string(name) + "]");
		result.insert(result.end(), found.begin(), found.end());
		return result;
	}

	std::vector<Rml::Element*> Docking::elementsWith(Rml::Element& root, const char* name, const std::string& value)
	{
		std::vector<Rml::Element*> result = elementsWith(root, name);
		result.erase(std::remove_if(result.begin(), result.end(),
						 [name, &value](const Rml::Element* element) { return attribute(*element, name) != value; }),
			result.end());
		return result;
	}

	// The first container of a set says which sections it has, before the user's order changes it. Not every container
	// has them all, e.g. only audio channels have an EQ (reference manual p. 479): a section that a later one brings
	// goes after the section before it there.
	bool Docking::learnSections(Attached& attached, Rml::Element& root, bool* addedButtons)
	{
		auto* document = dynamic_cast<Rml::ElementDocument*>(attached.document.get());
		if (document == nullptr)
			return false;
		bool learned = false;
		for (const Rml::Element* container : elementsWith(root, "sections"))
		{
			const std::string set = attribute(*container, "sections");
			if (set.empty())
				continue;
			std::vector<Section>& known = attached.sections[set];
			std::size_t at = 0; // where a new one goes
			for (int i = 0; i < container->GetNumChildren(); ++i)
				if (const Rml::Element* child = container->GetChild(i); child->HasAttribute("section"))
				{
					const std::string id = attribute(*child, "section");
					const auto it = std::find_if(
						known.begin(), known.end(), [&id](const Section& section) { return section.id == id; });
					if (it == known.end())
					{
						known.insert(known.begin() + static_cast<std::ptrdiff_t>(at),
							{id, attribute(*child, "label"), attribute(*child, "default") == "hidden"});
						learned = true;
					}
					else
					{
						at = static_cast<std::size_t>(it - known.begin());
					}
					++at;
				}
		}
		// The setup panes' buttons for the sections, in the docking window's document and, when root is in another
		// one, such as a floating strip's window (#1322), in that one too.
		std::vector<Rml::Element*> panes = elements(*document, "[setup]");
		if (Rml::ElementDocument* rootDocument = root.GetOwnerDocument(); rootDocument != document)
		{
			std::vector<Rml::Element*> inRoot = elements(*rootDocument, "[setup]");
			panes.insert(panes.end(), inRoot.begin(), inRoot.end());
		}
		bool added = false;
		for (Rml::Element* pane : panes)
		{
			const std::string set = attribute(*pane, "setup");
			if (set.empty())
				continue;
			const auto known = attached.sections.find(set);
			if (known == attached.sections.end())
				continue;
			for (const Section& section : known->second)
				if (pane->QuerySelector("[setup-section=" + section.id + "]") == nullptr)
				{
					Rml::Element* item = pane->AppendChild(pane->GetOwnerDocument()->CreateElement("button"));
					item->SetAttribute("type", "toggle");
					item->SetAttribute("setup-section", section.id);
					item->SetInnerRML(section.label);
					added = true;
				}
		}
		if (addedButtons != nullptr)
			*addedButtons = added;
		return learned;
	}

	void sectionsAdded(Rml::Element& element)
	{
		element.DispatchEvent(g_sectionsAddedEvent, {});
	}

	std::string setupPaneRml(const std::string& id, const std::string& set)
	{
		return R"(<menu id=")" + id + R"(" class="setup-pane"><div setup-presets=")" + set +
			R"("/><button setup-preset-save=")" + set +
			R"(" data-i18n="setup.savePreset">Save Preset</button>)"
			R"(<button setup-all=")" +
			set +
			R"(" data-i18n="setup.showAll">Show All</button>)"
			R"(<button setup-reset=")" +
			set +
			R"(" data-i18n="setup.resetAll">Reset All</button>)"
			R"(<div setup=")" +
			set + R"("/></menu>)";
	}

	void Docking::arrangeSections(Rml::Element& element)
	{
		// An element made for the document, or taken out of it, has none (Element::SetParent).
		Rml::ElementDocument* document = element.GetOwnerDocument();
		const auto attached = m_windows.find(sectionWindowOf(element));
		if (document == nullptr || attached == m_windows.end())
			return;
		// New sections update every document of the owner. A floating component's setup pane can be outside element; a
		// setup pane that got its buttons here is arranged too.
		bool addedButtons = false;
		const bool learned = learnSections(attached->second, element, &addedButtons);
		if (learned || addedButtons)
			applySectionDocuments(attached->first, attached->second);
		else if (document != attached->second.document.get())
			applySections(attached->first, attached->second, *document);
		else
			applySections(attached->first, attached->second, element);
		document->GetContext()->RequestNextUpdate(0);
	}

	bool Docking::fitSections(Rml::Context& context)
	{
		bool changed = false;
		for (auto& [name, attached] : m_windows)
		{
			const Rml::Element* document = attached.document.get();
			if (document == nullptr || document->GetContext() != &context || !document->IsVisible())
				continue;
			// A movable strip whose content was made again, such as the info line's, gets its grip back first.
			changed = prepareStrips(name, attached) || changed;
			for (const Rml::ObserverPtr<Rml::Element>& container : attached.fits)
				if (Rml::Element* element = container.get())
					changed = fit(*element) || changed;
		}
		// A floating strip's window fits its sections to its room too (#1322), and gets its bounds back once no menu
		// is open in it that had it grown (#2443).
		for (auto& [id, shown] : m_stripShown)
		{
			Rml::Element* document = shown.document.get();
			if (document == nullptr || document->GetContext() != &context || !document->IsVisible())
				continue;
			if (shown.normal && document->QuerySelector("menu.open") == nullptr)
			{
				m_shell.setBounds(shown.window, *shown.normal);
				shown.normal.reset();
				changed = true;
			}
			for (const Rml::ObserverPtr<Rml::Element>& container : shown.fits)
				if (Rml::Element* element = container.get())
					changed = fit(*element) || changed;
		}
		return changed;
	}

	bool Docking::fit(Rml::Element& container)
	{
		// What an element takes of the container's width, with its margins; a section or a spare part without room is
		// laid out out of the flow, so this is what it would take.
		const auto width = [](Rml::Element& child) { return child.GetBox().GetSize(Rml::BoxArea::Margin).x; };
		bool changed = false;
		const auto setNoRoom = [&changed](Rml::Element& element, bool noRoom)
		{
			if (element.IsClassSet("no-room") != noRoom)
			{
				element.SetClass("no-room", noRoom);
				changed = true;
			}
		};
		// A shown divider keeps the sections on its side shown (reference manual p. 65): divider="left" those before
		// it, divider="right" those after it. The others before the spacer can go.
		const int count = container.GetNumChildren();
		int first = 0;
		int end = count;
		for (int i = 0; i < count; ++i)
			if (const Rml::Element* child = container.GetChild(i); !child->IsClassSet("hidden"))
			{
				const std::string divider = attribute(*child, "divider");
				if (divider == "left")
					first = i + 1;
				else if (divider == "right" && end == count)
					end = i;
			}
		std::vector<Rml::Element*> sections; // the shown ones that can go
		float room = container.GetBox().GetSize(Rml::BoxArea::Content).x;
		bool beforeSpacer = true;
		for (int i = 0; i < count; ++i)
		{
			Rml::Element* child = container.GetChild(i);
			const bool section = child->HasAttribute("section");
			const bool canGo = beforeSpacer && i >= first && i < end;
			const Rml::Style::ComputedValues& computed = child->GetComputedValues();
			if (child->IsClassSet("spacer"))
				beforeSpacer = false;
			else if (section && canGo && !child->IsClassSet("hidden"))
				sections.push_back(child);
			else if (computed.display() != Rml::Style::Display::None &&
				(section || computed.position() != Rml::Style::Position::Absolute)) // not an open menu over it
				room -= width(*child);
			if (section && (child->IsClassSet("hidden") || !canGo))
			{
				setNoRoom(*child, false);
				for (Rml::Element* spare : elements(*child, "[fit=spare]"))
					setNoRoom(*spare, false);
			}
		}
		// The sections' spare parts go first, the last one first, until the sections fit; a part without room is out of
		// its section's flow, so not in its width. The room a part gives up is its own section's: if that section goes
		// too, the sections before it don't get that room.
		std::vector<float> takes;                             // what each section takes, without the parts given up
		std::vector<std::pair<Rml::Element*, size_t>> spares; // each with its section's index
		float need = 0.0F;
		for (Rml::Element* section : sections)
		{
			takes.push_back(width(*section));
			for (Rml::Element* spare : elements(*section, "[fit=spare]"))
			{
				spares.emplace_back(spare, takes.size() - 1);
				if (spare->IsClassSet("no-room"))
					takes.back() += width(*spare);
			}
			need += takes.back();
		}
		size_t given = 0;
		for (; need - room >= 0.01F && given < spares.size(); ++given)
		{
			const auto& [spare, owner] = spares[spares.size() - 1 - given];
			need -= width(*spare);
			takes[owner] -= width(*spare);
		}
		// Then the last sections go first: a section shows while it and those before it fit, within rounding.
		bool fits = true;
		for (size_t i = 0; i < sections.size(); ++i)
		{
			room -= takes[i];
			fits = fits && room > -0.01F;
			setNoRoom(*sections[i], !fits);
		}
		for (size_t i = 0; i < spares.size(); ++i) // shown with a section without room, for when it shows again
			setNoRoom(
				*spares[i].first, i + given >= spares.size() && !sections[spares[i].second]->IsClassSet("no-room"));
		// While a section has no room, the container says so too, so that its style can let the rest of its controls
		// give way only once the sections have gone (the mixer toolbar's word buttons, resources/styles/mixer.rcss).
		bool roomless = false;
		for (const Rml::Element* section : sections)
			roomless = roomless || section->IsClassSet("no-room");
		if (container.IsClassSet("sections-no-room") != roomless)
		{
			container.SetClass("sections-no-room", roomless);
			changed = true;
		}
		return changed;
	}

	// The zones' tab menus: Open in Separate Window, then an item to show or hide each tab. Made once per panel, since
	// a menu item mustn't go while its click is handled.
	void Docking::makeMenus(const std::string& name, Attached& attached)
	{
		auto* document = dynamic_cast<Rml::ElementDocument*>(attached.document.get());
		if (document == nullptr)
			return;
		for (const Rml::Element* zone : elements(*document, "[zone]"))
		{
			const std::string zoneName = attribute(*zone, "zone");
			if (zoneName == "main")
				continue;
			const std::string id = "tab-menu-" + zoneName;
			Rml::Element* menu = document->GetElementById(id);
			if (menu == nullptr)
			{
				menu = document->AppendChild(document->CreateElement("menu"));
				menu->SetId(id);
				Rml::Element* open = menu->AppendChild(document->CreateElement("menuitem"));
				open->SetAttribute("action", "float");
				open->SetAttribute("tabs", zoneName);
				open->SetInnerRML(Rml::StringUtilities::EncodeRml(m_strings.text("docking.openInWindow")));
				menu->AppendChild(document->CreateElement("menuseparator"));
			}
			for (const Panel& panel : m_panels)
				if (panel.window == name && panel.zone == zoneName &&
					menu->QuerySelector("[tab=" + panel.id + "]") == nullptr)
				{
					Rml::Element* item = menu->AppendChild(document->CreateElement("menuitem"));
					item->SetAttribute("type", "toggle");
					item->SetAttribute("tab", panel.id);
					item->SetInnerRML(Rml::StringUtilities::EncodeRml(m_strings.text(panel.title)));
				}
		}
	}

	void Docking::hideMenuBars()
	{
		m_menuBarsHidden = true;
		apply();
	}

	void Docking::addKeyCommands(KeyCommands& keys)
	{
		struct Toggle
		{
			const char* id;
			const char* name; // the zone or strip
			const char* description;
			std::vector<const char*> keys; // the reference's (manual p. 1572)
		};
		const std::array<Toggle, 10> toggles = {{
			{"window.menuBar", "menuBar", "Shows or hides the menu bar.", {}},
			{"window.channelZone", "channel", "Shows or hides the Channel zone.", {"Mod+Alt+C"}},
			{"window.leftZone", "left", "Shows or hides the left zone.", {"Mod+Alt+L", "Alt+I"}},
			{"window.rightZone", "right", "Shows or hides the right zone.", {"Mod+Alt+R"}},
			{"window.lowerZone", "lower", "Shows or hides the lower zone.", {"Mod+Alt+E", "Mod+Alt+B"}},
			{"window.toolbar", "toolbar", "Shows or hides the toolbar.", {}},
			{"window.infoLine", "infoLine", "Shows or hides the info line.", {"Mod+I"}},
			{"window.overviewLine", "overviewLine", "Shows or hides the overview line.", {"Alt+O"}},
			{"window.statusLine", "statusLine", "Shows or hides the status line.", {}},
			{"window.transportBar", "transportBar", "Shows or hides the transport bar.", {"Mod+Alt+T"}},
		}};
		for (const Toggle& toggle : toggles)
		{
			keys.add({toggle.id, toggle.description,
				[this, name = std::string(toggle.name)](Window& window, Rml::Element* /*zone*/)
				{
					const std::string docked = windowIn(window);
					if (docked.empty())
						return;
					setVisible(docked, name, !visible(docked, name));
					// Showing the lower zone with a key command gives it the keyboard focus (p. 100).
					if (name == "lower" && visible(docked, name))
						focus(docked, name);
				}});
			for (const char* binding : toggle.keys)
				keys.bind({binding, toggle.id});
		}
		m_keys = &keys;
		const std::array<std::pair<const char*, int>, 2> steps = {{{"window.previousTab", -1}, {"window.nextTab", 1}}};
		for (const auto& [id, step] : steps)
		{
			keys.add({id,
				step < 0 ? "Shows the previous tab of the zone with the focus."
						 : "Shows the next tab of the zone with the focus.",
				[this, step = step](Window& /*window*/, Rml::Element* zone)
				{
					const Rml::Element* element = closestWith(zone, "zone");
					if (element != nullptr)
						stepTab(windowOf(*element), attribute(*element, "zone"), step);
				}});
			keys.bind({step < 0 ? "Mod+Alt+Left" : "Mod+Alt+Right", id});
		}
		// Focus Next and Previous (p. 1565): the keyboard focus to the next and previous zone, as Tab and Shift+Tab do.
		const std::array<std::pair<const char*, int>, 2> focus = {{{"focus.previous", -1}, {"focus.next", 1}}};
		for (const auto& [id, step] : focus)
		{
			keys.add({id,
				step < 0 ? "Moves the keyboard focus to the previous zone."
						 : "Moves the keyboard focus to the next zone.",
				[this, step = step](Window& window, Rml::Element* zone)
				{
					Rml::Element* from = window.context().GetFocusElement();
					if (from == nullptr)
						from = zone;
					if (from != nullptr)
						focusZone(*from, step);
				}});
			keys.bind({step < 0 ? "Shift+Tab" : "Tab", id});
		}
	}

	std::string Docking::windowIn(Window& window) const
	{
		for (const auto& [name, attached] : m_windows)
			if (const Rml::Element* document = attached.document.get();
				document != nullptr && document->GetContext() == &window.context())
				return name;
		return {};
	}

	std::string Docking::windowOf(const Rml::Element& element) const
	{
		for (const auto& [name, attached] : m_windows)
			if (attached.document.get() == element.GetOwnerDocument())
				return name;
		// A floating strip's window belongs to its docking window too.
		for (const auto& [id, shown] : m_stripShown)
			if (shown.document.get() == element.GetOwnerDocument())
				if (const Strip* info = strip(id))
					return info->window;
		return {};
	}

	std::string Docking::sectionWindowOf(const Rml::Element& element) const
	{
		if (const std::string window = windowOf(element); !window.empty())
			return window;
		for (const auto& [id, shown] : m_shown)
			if (shown.document.get() == element.GetOwnerDocument())
				if (const Panel* info = panel(id))
					return info->window;
		return {};
	}

	const Panel* Docking::panel(const std::string& id) const
	{
		const auto it = std::find_if(m_panels.begin(), m_panels.end(), [&id](const Panel& p) { return p.id == id; });
		return it == m_panels.end() ? nullptr : &*it;
	}

	const Strip* Docking::strip(const std::string& id) const
	{
		const auto it = std::find_if(m_strips.begin(), m_strips.end(), [&id](const Strip& s) { return s.id == id; });
		return it == m_strips.end() ? nullptr : &*it;
	}

	bool Docking::floats(const std::string& id) const
	{
		const Strip* info = strip(id);
		return info != nullptr && info->create;
	}

	bool Docking::prepareStrips(const std::string& window, Attached& attached)
	{
		auto* document = dynamic_cast<Rml::ElementDocument*>(attached.document.get());
		if (document == nullptr)
			return false;
		bool changed = false;
		bool movable = false;
		for (const Rml::ObserverPtr<Rml::Element>& observed : attached.strips)
		{
			Rml::Element* element = observed.get();
			const Strip* info = element != nullptr ? strip(attribute(*element, "strip")) : nullptr;
			if (info == nullptr || info->window != window)
				continue;
			movable = true;
			if (!element->IsClassSet("movable"))
			{
				element->SetClass("movable", true);
				changed = true;
			}
			if (const Rml::Element* first = element->GetFirstChild();
				first != nullptr && first->IsClassSet("strip-grip"))
				continue;
			Rml::Element* grip = element->InsertBefore(document->CreateElement("div"), element->GetFirstChild());
			grip->SetClass("strip-grip", true);
			grip->SetAttribute("title", m_strings.text("docking.gripTip"));
			changed = true;
			// Its context menu, also one that came with the content, such as the transport bar's setup pane.
			if (const std::string menu = attribute(*element, "contextmenu"); !menu.empty())
				if (Rml::Element* found = document->GetElementById(menu))
					addDockItems(*found, info->create != nullptr, stripPlace(window, info->id), m_strings);
		}
		if (movable && attached.stripDrop.get() == nullptr)
		{
			Rml::Element* drop = document->AppendChild(document->CreateElement("div"));
			drop->SetClass("strip-drop", true);
			drop->SetClass("hidden", true);
			attached.stripDrop = drop->GetObserverPtr();
			changed = true;
		}
		return changed;
	}

	Json& Docking::stripEntry(const std::string& window, const std::string& name)
	{
		Json& strips = m_layout["windows"][window]["strips"];
		if (!strips.is_object())
			strips = Json::object();
		Json& entry = strips[name];
		if (!entry.is_object())
			entry = Json{{"visible", visible(window, name)}};
		return entry;
	}

	std::string Docking::defaultStripPlace(const std::string& window, const std::string& name) const
	{
		const auto attached = m_windows.find(window);
		if (attached != m_windows.end())
			if (const auto it = attached->second.stripDefaults.find(name); it != attached->second.stripDefaults.end())
				return it->second;
		return "bottom";
	}

	std::string Docking::stripPlace(const std::string& window, const std::string& name) const
	{
		if (const Json* entry = find(m_layout, {"windows", window, "strips", name});
			entry != nullptr && entry->is_object())
			if (const Json* place = find(*entry, {"place"}); place != nullptr && place->is_string())
			{
				const std::string value = place->get<std::string>();
				if (value == "top" || value == "bottom" || (value == "floating" && floats(name)))
					return value;
			}
		return defaultStripPlace(window, name);
	}

	void Docking::setStripPlace(const std::string& window, const std::string& name, const std::string& place)
	{
		if (place != "top" && place != "bottom" && place != "floating")
			return;
		if (element(window, "[strip=" + name + "]") == nullptr)
			return;
		if (place == "floating" && !floats(name)) // only a strip registered with content to float
			return;
		if (stripPlace(window, name) == place)
			return;
		Json& entry = stripEntry(window, name);
		// A window that is about to close keeps its bounds, for the next time the strip floats.
		if (const StripShown& shown = m_stripShown[name]; shown.window != 0 && m_shell.find(shown.window) != nullptr)
			keepBounds(entry, stripBounds(shown), m_shell.displays());
		entry["place"] = place;
		if (place != "floating")
			m_stripDocked[window + "/" + name] = place;
		save();
		apply();
	}

	Window* Docking::stripWindow(const std::string& id)
	{
		const auto it = m_stripShown.find(id);
		return it == m_stripShown.end() || it->second.window == 0 ? nullptr : m_shell.find(it->second.window);
	}

	Json& Docking::zone(const std::string& window, const std::string& zone)
	{
		Json& json = m_layout["windows"][window]["zones"][zone];
		if (!json.is_object())
			json = Json::object();
		return json;
	}

	Json* Docking::size(const std::string& window, const std::string& name)
	{
		const auto attached = m_windows.find(window);
		const bool open = attached != m_windows.end() && attached->second.document.get() != nullptr;
		bool resizable = false;
		bool isZone = false;
		if (open)
		{
			resizable = element(window, "[resizable=" + name + "]") != nullptr;
			isZone = !resizable && element(window, "[zone=" + name + "]") != nullptr;
		}
		else if (const auto names = m_sizeNames.find(window); names != m_sizeNames.end())
		{
			resizable = names->second.resizables.count(name) != 0;
			isZone = !resizable && names->second.zones.count(name) != 0;
		}
		if (resizable)
		{
			Json& sizes = m_layout["windows"][window]["sizes"];
			if (!sizes.is_object())
				sizes = Json::object();
			return &sizes[name];
		}
		if (isZone)
			return &zone(window, name)["size"];
		logging::warning("The docking system doesn't know {} in window {}: no zone or resizable element", name, window);
		return nullptr;
	}

	Rml::Element* Docking::element(const std::string& window, const std::string& selector) const
	{
		const auto it = m_windows.find(window);
		Rml::Element* document = it == m_windows.end() ? nullptr : it->second.document.get();
		return document == nullptr ? nullptr : document->QuerySelector(selector);
	}

	bool Docking::visible(const std::string& window, const std::string& name) const
	{
		if (m_menuBarsHidden && name == "menuBar")
			return false;
		if (const Rml::Element* zone = element(window, "[zone=" + name + "]"))
		{
			const Json* value = find(m_layout, {"windows", window, "zones", name, "visible"});
			return value != nullptr && value->is_boolean() ? value->get<bool>()
														   : attribute(*zone, "default") != "hidden";
		}
		const Json* value = find(m_layout, {"windows", window, "strips", name});
		if (value != nullptr && value->is_boolean())
			return value->get<bool>();
		if (value != nullptr && value->is_object())
			if (const Json* shown = find(*value, {"visible"}); shown != nullptr && shown->is_boolean())
				return shown->get<bool>();
		const Rml::Element* shownBy = element(window, "[strip=" + name + "]");
		if (shownBy == nullptr)
			shownBy = element(window, "[zone-panel=" + name + "]");
		if (shownBy == nullptr)
			return true;
		const std::string shown = attribute(*shownBy, "default");
		return shown != "hidden" && (shown != "title-bar" || !g_menuBarInTitleBar);
	}

	void Docking::setVisible(const std::string& window, const std::string& name, bool visible)
	{
		if (element(window, "[zone=" + name + "]") != nullptr)
		{
			zone(window, name)["visible"] = visible;
		}
		else
		{
			Json& strips = m_layout["windows"][window]["strips"];
			if (!strips.is_object())
				strips = Json::object();
			// An entry that says where the strip is keeps its place; a plain one stays a boolean.
			if (strips[name].is_object())
				strips[name]["visible"] = visible;
			else
				strips[name] = visible;
		}
		save();
		apply();
	}

	void Docking::setSize(const std::string& window, const std::string& name, double dp)
	{
		Json* entry = size(window, name);
		if (entry == nullptr)
			return;
		*entry = std::max(dp, 0.0);
		save();
		apply();
	}

	std::vector<std::string> Docking::tabs(const std::string& window, const std::string& name) const
	{
		std::vector<std::string> result;
		for (const std::string& id : strings(find(m_layout, {"windows", window, "zones", name, "tabs"})))
		{
			const Panel* known = panel(id);
			if (known != nullptr && known->window == window && known->zone == name && !contains(result, id))
				result.push_back(id);
		}
		for (const Panel& panel : m_panels)
			if (panel.window == window && panel.zone == name && !contains(result, panel.id))
				result.push_back(panel.id);
		return result;
	}

	std::vector<std::string> Docking::shownTabs(const std::string& window, const std::string& name) const
	{
		std::vector<std::string> result;
		for (const std::string& id : tabs(window, name))
		{
			const Json* floating = find(m_layout, {"panels", id, "floating"});
			if (!tabHidden(*panel(id)) && (floating == nullptr || !floating->is_boolean() || !floating->get<bool>()))
				result.push_back(id);
		}
		return result;
	}

	bool Docking::tabHidden(const Panel& panel) const
	{
		if (contains(strings(find(m_layout, {"windows", panel.window, "zones", panel.zone, "hidden"})), panel.id))
			return true;
		const Json* shown = find(m_layout, {"panels", panel.id, "tabShown"});
		return panel.hidden && (shown == nullptr || !shown->is_boolean() || !shown->get<bool>());
	}

	void Docking::showTab(const std::string& id)
	{
		if (const Panel* shown = panel(id))
		{
			zone(shown->window, shown->zone)["active"] = id;
			save();
			apply();
		}
	}

	void Docking::stepTab(const std::string& window, const std::string& name, int step)
	{
		const std::vector<std::string> shown = shownTabs(window, name);
		if (shown.empty())
			return;
		const auto count = static_cast<int>(shown.size());
		const auto index = static_cast<int>(activeTab(shown, window, name));
		zone(window, name)["active"] = shown[static_cast<size_t>((index + (step % count) + count) % count)];
		save();
		apply();
	}

	void Docking::moveTab(const std::string& id, const std::string& before)
	{
		const Panel* moved = panel(id);
		const Panel* target = panel(before);
		if (moved == nullptr || target == nullptr || id == before || moved->window != target->window ||
			moved->zone != target->zone)
			return;
		std::vector<std::string> order = tabs(moved->window, moved->zone);
		const auto to = std::find(order.begin(), order.end(), before) - order.begin();
		order.erase(std::find(order.begin(), order.end(), id));
		order.insert(order.begin() + to, id); // where before was: after it when moving right, before it when left
		zone(moved->window, moved->zone)["tabs"] = order;
		save();
		apply();
	}

	void Docking::setTabHidden(const std::string& id, bool hidden)
	{
		const Panel* tab = panel(id);
		if (tab == nullptr)
			return;
		Json& json = zone(tab->window, tab->zone);
		std::vector<std::string> list = strings(find(json, {"hidden"}));
		list.erase(std::remove(list.begin(), list.end(), id), list.end());
		if (hidden)
			list.push_back(id);
		json["hidden"] = list;
		m_layout["panels"][id]["tabShown"] = !hidden;
		save();
		apply();
	}

	void Docking::setFloating(const std::string& id, bool floating)
	{
		if (panel(id) == nullptr)
			return;
		Json& json = m_layout["panels"][id];
		if (!json.is_object())
			json = Json::object();
		json["floating"] = floating;
		if (const Shown& shown = m_shown[id]; shown.window != 0 && !floating)
			keepBounds(json, m_shell.bounds(shown.window), m_shell.displays());
		save();
		apply();
	}

	const Docking::Section* Docking::section(
		const std::string& window, const std::string& set, const std::string& id) const
	{
		const auto attached = m_windows.find(window);
		if (attached == m_windows.end())
			return nullptr;
		const auto sections = attached->second.sections.find(set);
		if (sections == attached->second.sections.end())
			return nullptr;
		const auto it = std::find_if(sections->second.begin(), sections->second.end(),
			[&id](const Section& section) { return section.id == id; });
		return it == sections->second.end() ? nullptr : &*it;
	}

	std::vector<std::string> Docking::sections(const std::string& window, const std::string& set) const
	{
		std::vector<std::string> result;
		for (const std::string& id : strings(find(m_layout, {"windows", window, "sections", set, "order"})))
			if (section(window, set, id) != nullptr && !contains(result, id))
				result.push_back(id);
		// A section the saved order doesn't name, such as one new since it was saved, goes after the section before it
		// in the document.
		if (const auto attached = m_windows.find(window); attached != m_windows.end())
			if (const auto known = attached->second.sections.find(set); known != attached->second.sections.end())
			{
				auto at = result.begin();
				for (const Section& entry : known->second)
				{
					if (const auto it = std::find(result.begin(), result.end(), entry.id); it != result.end())
						at = it + 1;
					else
						at = result.insert(at, entry.id) + 1;
				}
			}
		return result;
	}

	bool Docking::sectionHidden(const std::string& window, const std::string& set, const std::string& id) const
	{
		// The saved hidden list counts for the sections the saved set knows, those its order or its hidden list
		// names; one it doesn't know yet, new since it was saved, has its default, and so has one its default list
		// names, which was kept in the order while the window didn't know it.
		if (const Json* hidden = find(m_layout, {"windows", window, "sections", set, "hidden"}); hidden != nullptr &&
			hidden->is_array() &&
			!contains(strings(find(m_layout, {"windows", window, "sections", set, "default"})), id))
		{
			const std::vector<std::string> names = strings(hidden);
			if (contains(names, id) ||
				contains(strings(find(m_layout, {"windows", window, "sections", set, "order"})), id))
				return contains(names, id);
		}
		const Section* known = section(window, set, id);
		return known != nullptr && known->hidden;
	}

	Json& Docking::sectionsJson(const std::string& window, const std::string& set)
	{
		Json& json = m_layout["windows"][window]["sections"][set];
		if (!json.is_object())
			json = Json::object();
		return json;
	}

	void Docking::moveSection(
		const std::string& window, const std::string& set, const std::string& id, const std::string& before)
	{
		std::vector<std::string> order = sections(window, set);
		const auto from = std::find(order.begin(), order.end(), id);
		const auto to = std::find(order.begin(), order.end(), before);
		if (from == order.end() || to == order.end() || id == before)
			return;
		const auto index = to - order.begin();
		order.erase(from);
		order.insert(order.begin() + index, id); // where before was, as for tabs
		const auto known = [&](const std::string& name) { return section(window, set, name) != nullptr; };
		Json& json = sectionsJson(window, set);
		json["order"] = keepUnknown(order, find(json, {"order"}), known);
		save();
		apply();
	}

	void Docking::setSectionHidden(
		const std::string& window, const std::string& set, const std::string& id, bool hidden)
	{
		if (changeSection(window, set, id, hidden))
		{
			save();
			apply();
		}
	}

	void Docking::showAllSections(const std::string& window, const std::string& set)
	{
		// One save for all, not one for each section (#566).
		bool changed = false;
		for (const std::string& id : sections(window, set))
			changed = changeSection(window, set, id, false) || changed;
		if (changed)
		{
			save();
			apply();
		}
	}

	bool Docking::changeSection(const std::string& window, const std::string& set, const std::string& id, bool hidden)
	{
		if (section(window, set, id) == nullptr)
			return false;
		// Every hidden one, so that the defaults no longer count, and the order, so that a later set can tell which
		// sections this one had; with those the window doesn't know. Without a saved hidden list those still have
		// their defaults, which the window doesn't know either: the default list names them, so that they keep them.
		const std::vector<std::string> order = sections(window, set);
		std::vector<std::string> list;
		for (const std::string& name : order)
			if (name == id ? hidden : sectionHidden(window, set, name))
				list.push_back(name);
		const auto known = [&](const std::string& name) { return section(window, set, name) != nullptr; };
		Json& json = sectionsJson(window, set);
		const Json* savedHidden = find(json, {"hidden"});
		std::vector<std::string> defaults;
		for (const std::string& name :
			strings(find(json, {savedHidden != nullptr && savedHidden->is_array() ? "default" : "order"})))
			if (!known(name))
				defaults.push_back(name);
		json["order"] = keepUnknown(order, find(json, {"order"}), known);
		json["hidden"] = keepUnknown(list, savedHidden, known);
		if (defaults.empty())
			json.erase("default");
		else
			json["default"] = defaults;
		return true;
	}

	void Docking::resetSections(const std::string& window, const std::string& set)
	{
		if (const Json* sets = find(m_layout, {"windows", window, "sections"});
			sets != nullptr && sets->is_object() && sets->contains(set))
		{
			m_layout["windows"][window]["sections"].erase(set);
			save();
			apply();
		}
		if (m_reset)
			m_reset(window, set);
	}

	void Docking::savePreset(const std::string& window, const std::string& set, const std::string& name)
	{
		if (name.empty())
			return;
		Json hidden = Json::array();
		for (const std::string& id : sections(window, set))
			if (sectionHidden(window, set, id))
				hidden.push_back(id);
		Json list = Json::array();
		for (const Json& preset : m_presets.value(set, Json::array()))
			if (preset.value("name", std::string()) != name)
				list.push_back(preset);
		list.push_back({{"name", name}, {"order", sections(window, set)}, {"hidden", hidden}});
		m_presets[set] = list;
		m_binding.send("settings.set", {{"key", "ui.setupPresets"}, {"value", m_presets}});
		apply();
	}

	void Docking::recallPreset(const std::string& window, const std::string& set, const std::string& name)
	{
		for (const Json& preset : m_presets.value(set, Json::array()))
			if (preset.value("name", std::string()) == name)
			{
				Json& json = sectionsJson(window, set);
				json["order"] = preset.value("order", Json::array());
				json["hidden"] = preset.value("hidden", Json::array());
				json.erase("default");
				save();
				apply();
				return;
			}
	}

	void Docking::openPresetDialog(Rml::Context& context, const std::string& window, const std::string& set)
	{
		// Open for another pane, maybe in another window: it moves to this one.
		if (Rml::Element* open = m_presetDialog.get())
		{
			open->RemoveEventListener(m_closeEvent, this);
			m_presetDialog.reset();
			open->GetOwnerDocument()->Close();
		}
		const std::string path =
			std::filesystem::path(m_panelWindow).replace_filename("setup-preset.rml").generic_u8string();
		Rml::ElementDocument* dialog = context.LoadDocument(path);
		if (dialog == nullptr)
		{
			logging::warning("The docking system can't open the dialog {}", path);
			return;
		}
		dialog->AddEventListener(m_closeEvent, this);
		dialog->Show(Rml::ModalFlag::Modal);
		m_presetDialog = dialog->GetObserverPtr();
		m_presetWindow = window;
		m_presetSet = set;
	}

	void Docking::presetDialogClosed(Rml::Event& event)
	{
		Rml::ElementDocument* dialog = event.GetTargetElement()->GetOwnerDocument();
		dialog->RemoveEventListener(m_closeEvent, this);
		m_presetDialog.reset();
		if (event.GetParameter<Rml::String>("result", "") != "ok")
			return;
		const auto* field = dynamic_cast<Rml::ElementFormControl*>(dialog->GetElementById("setup-preset-name"));
		if (field != nullptr)
			later([this, window = m_presetWindow, set = m_presetSet, name = field->GetValue()]
				{ savePreset(window, set, name); });
	}

	void Docking::open(const std::string& id)
	{
		const Panel* shown = panel(id);
		if (shown == nullptr)
			return;
		if (const Json* floating = find(m_layout, {"panels", id, "floating"});
			floating != nullptr && floating->is_boolean() && floating->get<bool>())
		{
			// Its window may be behind another one or minimized.
			if (const Window* window = windowOf(id))
				m_shell.raise(window->id());
			return;
		}
		Json& json = zone(shown->window, shown->zone);
		if (std::vector<std::string> hidden = strings(find(json, {"hidden"})); contains(hidden, id))
		{
			hidden.erase(std::remove(hidden.begin(), hidden.end(), id), hidden.end());
			json["hidden"] = hidden;
		}
		m_layout["panels"][id]["tabShown"] = true;
		json["active"] = id;
		json["visible"] = true;
		save();
		apply();
	}

	Window* Docking::windowOf(const std::string& panel)
	{
		const auto it = m_shown.find(panel);
		return it == m_shown.end() || it->second.window == 0 ? nullptr : m_shell.find(it->second.window);
	}

	void Docking::save()
	{
		m_unsaved = false;
		m_saves.insert(m_binding.send("settings.set", {{"key", "ui.layout"}, {"value", m_layout}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_saves.erase(result.request);
				if (!result.ok())
					logging::warning("The window layout couldn't be saved: {}", result.error);
			}));
	}

	void Docking::saveWindows()
	{
		const std::vector<Display> displays = m_shell.displays();
		bool changed = m_unsaved;
		bool reopened = false; // a window opened or closed, and with it its panels in windows of their own
		for (const auto& [id, shown] : m_shown)
			if (shown.window != 0 && m_shell.find(shown.window) != nullptr)
				changed = keepBounds(m_layout["panels"][id], m_shell.bounds(shown.window), displays) || changed;
		// A floating strip's window keeps its bounds and monitor in its strip's entry (#1322).
		for (const auto& [id, shown] : m_stripShown)
			if (shown.window != 0 && m_shell.find(shown.window) != nullptr)
				if (const Strip* info = strip(id))
					changed = keepBounds(stripEntry(info->window, id), stripBounds(shown), displays) || changed;
		for (AppWindow& window : m_appWindows)
		{
			const WindowId id = window.current();
			const bool open = id != 0 && m_shell.find(id) != nullptr;
			const bool opened = open != window.open;
			reopened = reopened || opened;
			bool maximized = open && m_shell.maximized(id);
			// A maximized window keeps its normal bounds, unless it opened maximized.
			const Rect bounds =
				open && (!maximized || opened || window.bounds.width <= 0) ? m_shell.bounds(id) : window.bounds;
			// A window that was maximized when it closed opens maximized again.
			if (open && opened && !maximized && savedMaximized(window.name))
			{
				m_shell.setMaximized(id, true);
				maximized = true;
			}
			const bool moved = open && !(bounds == window.bounds);
			const bool zoomed = open && maximized != window.maximized;
			window.open = open;
			window.bounds = bounds;
			if (open)
				window.maximized = maximized;
			if (!opened && !moved && !zoomed)
				continue;
			Json& entry = m_layout["windows"][window.name];
			if (!entry.is_object())
				entry = Json::object();
			if (window.setOpen && entry.value("open", false) != open)
			{
				entry["open"] = open;
				changed = true;
			}
			if (!open)
				continue;
			changed = keepBounds(entry, bounds, displays) || changed;
			if (maximized != savedMaximized(window.name))
			{
				if (maximized)
					entry["maximized"] = true;
				else
					entry.erase("maximized");
				changed = true;
			}
		}
		if (changed)
			save();
		if (reopened)
		{
			applyFloating(false);
			applyFloating(true);
			applyStrips(false);
			applyStrips(true);
		}
	}

	void Docking::addWindow(const std::string& name, std::function<WindowId()> current,
		std::function<void(bool open)> setOpen, std::function<void()> placed)
	{
		AppWindow window{name, std::move(current), std::move(setOpen), std::move(placed), false, {}, false};
		const WindowId id = window.current();
		window.open = id != 0 && m_shell.find(id) != nullptr;
		if (window.open)
		{
			if (!window.setOpen) // the main window, where it was
				if (const std::optional<Rect> saved = bounds(name))
					m_shell.setBounds(id, *saved);
			window.bounds = m_shell.bounds(id);
			if (!window.setOpen && savedMaximized(name))
				m_shell.setMaximized(id, true);
			window.maximized = m_shell.maximized(id);
		}
		// ui.layout from the last session can have it open while it is closed now, or the other way round: corrected
		// at once, so that a workspace added now has it as it is.
		if (window.setOpen)
			if (const Json* open = find(m_layout, {"windows", name, "open"});
				(open != nullptr && open->is_boolean() && open->get<bool>()) != window.open)
			{
				Json& entry = m_layout["windows"][name];
				if (!entry.is_object())
					entry = Json::object();
				entry["open"] = window.open;
				save();
			}
		m_appWindows.push_back(std::move(window));
		applyFloating(false); // its panels in windows of their own, while it is closed
	}

	std::optional<Rect> Docking::bounds(const std::string& name) const
	{
		return savedBounds(find(m_layout, {"windows", name}), g_panelWindowSize, m_shell.displays());
	}

	void Docking::applyWindows()
	{
		for (AppWindow& window : m_appWindows)
		{
			const WindowId id = window.current();
			const bool open = id != 0 && m_shell.find(id) != nullptr;
			const Json* wanted = find(m_layout, {"windows", window.name, "open"});
			const bool opens = wanted != nullptr && wanted->is_boolean() && wanted->get<bool>();
			if (window.setOpen && open != opens)
			{
				window.setOpen(opens); // which opens it at its bounds from ui.layout
				continue;
			}
			if (!open)
				continue;
			const bool maximized = savedMaximized(window.name);
			if (const std::optional<Rect> saved = bounds(window.name))
			{
				m_shell.setMaximized(id, false); // the saved bounds are the normal ones
				m_shell.setBounds(id, *saved);
				window.bounds = m_shell.bounds(id);
				if (window.placed)
					window.placed(); // bounds it changes go into ui.layout with the next saveWindows
			}
			m_shell.setMaximized(id, maximized);
			window.maximized = maximized;
		}
	}

	std::optional<int> Docking::fittedWidth(const std::string& name) const
	{
		const Json* width = find(m_layout, {"windows", name, "fittedWidth"});
		if (width == nullptr || !width->is_number_integer())
			return std::nullopt;
		return width->get<int>();
	}

	void Docking::setFittedWidth(const std::string& name, int width)
	{
		Json& entry = m_layout["windows"][name];
		if (!entry.is_object())
			entry = Json::object();
		if (entry.value("fittedWidth", Json()) == width)
			return;
		entry["fittedWidth"] = width;
		m_unsaved = true;
	}

	std::string Docking::windowPage(const std::string& name) const
	{
		const Json* page = find(m_layout, {"windows", name, "page"});
		return page != nullptr && page->is_string() ? page->get<std::string>() : std::string();
	}

	void Docking::setWindowPage(const std::string& name, const std::string& page)
	{
		Json& entry = m_layout["windows"][name];
		if (!entry.is_object())
			entry = Json::object();
		if (entry.value("page", Json()) == page)
			return;
		entry["page"] = page;
		m_unsaved = true;
	}

	std::optional<float> Docking::boundsScale(const std::string& name) const
	{
		const Json* scale = find(m_layout, {"windows", name, "uiScale"});
		if (scale == nullptr || !scale->is_number() || !(scale->get<float>() > 0.0F))
			return std::nullopt;
		return scale->get<float>();
	}

	void Docking::setBoundsScale(const std::string& name, float scale)
	{
		Json& entry = m_layout["windows"][name];
		if (!entry.is_object())
			entry = Json::object();
		if (entry.value("uiScale", Json()) == scale)
			return;
		entry["uiScale"] = scale;
		m_unsaved = true;
	}

	bool Docking::savedMaximized(const std::string& name) const
	{
		const Json* maximized = find(m_layout, {"windows", name, "maximized"});
		return maximized != nullptr && maximized->is_boolean() && maximized->get<bool>();
	}

	void Docking::applySize(Rml::Element& element, const Json* saved)
	{
		const double dp =
			saved != nullptr && saved->is_number() ? saved->get<double>() : element.GetAttribute<double>("size", -1.0);
		if (!(dp >= 0.0)) // NaN too
			return;
		const Rml::Element* parent = element.GetParentNode();
		const bool column = parent != nullptr &&
			(parent->GetComputedValues().flex_direction() == Rml::Style::FlexDirection::Column ||
				parent->GetComputedValues().flex_direction() == Rml::Style::FlexDirection::ColumnReverse);
		const Rml::Property length(static_cast<float>(std::min(dp, g_mostSize)), Rml::Unit::DP);
		if (column)
			element.SetProperty(Rml::PropertyId::Height, length);
		else
			element.SetProperty(Rml::PropertyId::Width, length);
	}

	void Docking::apply()
	{
		applyFloating(false);
		applyStrips(false);
		for (auto& [name, attached] : m_windows)
			applyWindow(name, attached);
		applyFloating(true);
		applyStrips(true);
	}

	void Docking::applyWindow(const std::string& window, Attached& attached)
	{
		auto* document = dynamic_cast<Rml::ElementDocument*>(attached.document.get());
		if (document == nullptr)
			return;
		for (Rml::Element* zone : elements(*document, "[zone]"))
		{
			const std::string zoneName = attribute(*zone, "zone");
			if (zoneName == "main")
				continue;
			const bool shown = visible(window, zoneName);
			zone->SetClass("hidden", !shown);
			// The keyboard focus leaves a zone that hides, for the main zone, so that the zone's keys no longer apply.
			if (const Rml::Element* focus = document->GetContext()->GetFocusElement(); !shown && inside(focus, zone))
				if (Rml::Element* main = document->QuerySelector("[zone=main]"))
					main->Focus();
			for (Rml::Element* splitter : elements(*document, "splitter[for=" + zoneName + "]"))
				splitter->SetClass("hidden", !shown);
			applySize(*zone, find(m_layout, {"windows", window, "zones", zoneName, "size"}));
			applyTabs(attached, *zone, window, zoneName);
		}
		for (Rml::Element* sized : elements(*document, "[resizable]"))
			applySize(*sized, find(m_layout, {"windows", window, "sizes", attribute(*sized, "resizable")}));
		// The strips sit above or below the zones as ui.layout says: the top ones before the zones, the bottom ones
		// after them, each in the document's order. A floating strip's element hides; its window shows it (#1322).
		std::vector<Rml::Element*> tops;
		std::vector<Rml::Element*> bottoms;
		for (Rml::Element* stripElement : elements(*document, "[strip]"))
		{
			const std::string name = attribute(*stripElement, "strip");
			const std::string place = stripPlace(window, name);
			const bool floating = place == "floating";
			if (!stripElement->IsClassSet("hidden"))
			{
				std::string key = window;
				key += '/';
				key += name;
				m_stripHeights[key] =
					stripElement->GetBox().GetSize().y / document->GetContext()->GetDensityIndependentPixelRatio();
			}
			stripElement->SetClass("hidden", floating || !visible(window, name));
			(place == "top" ? tops : bottoms).push_back(stripElement);
		}
		// Panels stay where they are in the window, inside a zone, and show and hide as strips do.
		for (Rml::Element* panel : elements(*document, "[zone-panel]"))
			panel->SetClass("hidden", !visible(window, attribute(*panel, "zone-panel")));
		if (Rml::Element* zones = document->QuerySelector(".zones"))
			if (Rml::Element* parent = zones->GetParentNode())
			{
				// Moves the strip to just before the element, or just after it when before is null.
				const auto move = [parent](Rml::Element* strip, Rml::Element* before, Rml::Element* after)
				{
					if (before != nullptr)
					{
						if (strip->GetNextSibling() == before)
							return strip;
						Rml::ElementPtr taken = strip->GetParentNode()->RemoveChild(strip);
						return parent->InsertBefore(std::move(taken), before);
					}
					if (after != nullptr && strip->GetPreviousSibling() == after)
						return strip;
					Rml::ElementPtr taken = strip->GetParentNode()->RemoveChild(strip);
					return parent->InsertBefore(std::move(taken), after != nullptr ? after->GetNextSibling() : nullptr);
				};
				Rml::Element* anchor = zones;
				for (Rml::Element* strip : tops)
					move(strip, anchor, nullptr);
				Rml::Element* after = anchor;
				for (Rml::Element* strip : bottoms)
					after = move(strip, nullptr, after);
			}
		// The movable strips' grips and dock items, then the context menu items that dock a strip or float it check
		// where the strip is, in the docking window's document and in a floating strip's window of its own (#1322).
		prepareStrips(window, attached);
		const auto checkStripItems = [this, &window](Rml::ElementDocument& doc)
		{
			for (Rml::Element* item : elements(doc, "menuitem[strip-place]"))
			{
				const Rml::Element* menu = item;
				while (menu != nullptr && menu->GetTagName() != "menu")
					menu = menu->GetParentNode();
				if (menu == nullptr || menu->GetId().empty())
					continue;
				const Rml::Element* stripElement = doc.QuerySelector("[strip][contextmenu=" + menu->GetId() + "]");
				if (stripElement == nullptr)
					continue;
				if (stripPlace(window, attribute(*stripElement, "strip")) == attribute(*item, "strip-place"))
					item->SetAttribute("checked", "");
				else
					item->RemoveAttribute("checked");
			}
		};
		checkStripItems(*document);
		// Show Menu Bar in the title bar's context menu of a window with a menu bar (Windows, reference manual p. 55).
		if (document->QuerySelector("[strip=menuBar]") != nullptr)
			for (const Window* shown : m_shell.windows())
				if (&shown->context() == document->GetContext())
					m_shell.setMenuBarShown(shown->id(), visible(window, "menuBar"));
		for (const char* strip : {"toolbar", "infoLine", "overviewLine", "statusLine", "transportBar"})
			document->SetClass(std::string("no-") + strip, !visible(window, strip));
		// The toggles check what they toggle, in the docking window's document and in a floating strip's window of
		// its own (#1322).
		const auto checkToggles = [this, &window](Rml::ElementDocument& doc)
		{
			for (Rml::Element* toggle : elements(doc, "[toggle]"))
			{
				if (m_menuBarsHidden && attribute(*toggle, "toggle") == "menuBar")
					toggle->SetClass("hidden", true);
				if (visible(window, attribute(*toggle, "toggle")))
					toggle->SetAttribute("checked", "");
				else
					toggle->RemoveAttribute("checked");
			}
		};
		checkToggles(*document);
		applySectionDocuments(window, attached);
		// A floating strip's window of this window shows the same sections, with its dock items checked (#1322).
		for (auto& [id, shown] : m_stripShown)
		{
			const Strip* info = strip(id);
			auto* stripDocument = dynamic_cast<Rml::ElementDocument*>(shown.document.get());
			if (info == nullptr || info->window != window || stripDocument == nullptr)
				continue;
			checkStripItems(*stripDocument);
			checkToggles(*stripDocument);
			stripDocument->GetContext()->RequestNextUpdate(0);
		}
		for (Rml::Element* item : elements(*document, "menuitem[tab]"))
		{
			const Panel* tab = panel(attribute(*item, "tab"));
			const bool shown = tab != nullptr && !tabHidden(*tab);
			if (shown)
				item->SetAttribute("checked", "");
			else
				item->RemoveAttribute("checked");
		}
		document->GetContext()->RequestNextUpdate(0);
	}

	// The containers of sections in root, root too, and its setup panes.
	void Docking::applySections(const std::string& window, const Attached& attached, Rml::Element& root)
	{
		for (const auto& [set, known] : attached.sections)
		{
			const std::vector<std::string> order = sections(window, set);
			for (Rml::Element* container : elementsWith(root, "sections", set))
			{
				arrange(*container, "section", order);
				for (Rml::Element* part : elements(*container, "[section]"))
					part->SetClass("hidden", sectionHidden(window, set, attribute(*part, "section")));
			}
			for (Rml::Element* pane : elementsWith(root, "setup", set))
			{
				arrange(*pane, "setup-section", order);
				for (Rml::Element* item : elements(*pane, "[setup-section]"))
				{
					if (sectionHidden(window, set, attribute(*item, "setup-section")))
						item->RemoveAttribute("checked");
					else
						item->SetAttribute("checked", "");
				}
			}
		}
		// Save Preset has nothing to save while the window doesn't know the set's sections, such as a mixer window
		// without channels.
		for (Rml::Element* save : elementsWith(root, "setup-preset-save"))
		{
			if (sections(window, attribute(*save, "setup-preset-save")).empty())
				save->SetAttribute("disabled", "");
			else
				save->RemoveAttribute("disabled");
		}
		// The presets' buttons, made again only when the presets changed, since a button mustn't go while its click is
		// handled.
		for (Rml::Element* list : elementsWith(root, "setup-presets"))
		{
			std::vector<std::string> names;
			for (const Json& preset : m_presets.value(attribute(*list, "setup-presets"), Json::array()))
				names.push_back(preset.value("name", std::string()));
			std::vector<std::string> built;
			for (const Rml::Element* item : elements(*list, "[setup-preset]"))
				built.push_back(attribute(*item, "setup-preset"));
			if (names == built)
				continue;
			while (list->HasChildNodes())
				list->RemoveChild(list->GetFirstChild());
			for (const std::string& name : names)
			{
				Rml::Element* item = list->AppendChild(list->GetOwnerDocument()->CreateElement("button"));
				item->SetAttribute("setup-preset", name);
				item->SetInnerRML(Rml::StringUtilities::EncodeRml(name));
			}
		}
	}

	// Builds the zone's tab group again when its tabs changed, keeping what the panels that stay in it show, and
	// shows the active tab.
	void Docking::applyTabs(
		Attached& attached, Rml::Element& zone, const std::string& window, const std::string& zoneName)
	{
		auto* tabset = dynamic_cast<Rml::ElementTabSet*>(zone.QuerySelector("tabset"));
		if (tabset == nullptr)
			return;
		Rml::ElementDocument* document = zone.GetOwnerDocument();
		const std::vector<std::string> shown = shownTabs(window, zoneName);
		std::vector<std::string>& built = attached.tabs[zoneName];
		if (shown != built)
		{
			const Rml::Element* panels = tabset->QuerySelector("panels");
			for (int i = tabset->GetNumTabs() - 1; i >= 0; --i)
			{
				if (panels != nullptr && static_cast<size_t>(i) < built.size())
				{
					Shown& content = m_shown[built[static_cast<size_t>(i)]];
					Rml::Element* panel = panels->GetChild(i);
					if (content.element != nullptr && panel != nullptr && content.element->GetParentNode() == panel)
						content.parked = panel->RemoveChild(content.element);
				}
				tabset->RemoveTab(i);
			}
			for (size_t i = 0; i < shown.size(); ++i)
			{
				const Panel& info = *panel(shown[i]);
				Rml::ElementPtr tab = document->CreateElement("tab");
				tab->SetAttribute("panel", info.id);
				tab->SetInnerRML(Rml::StringUtilities::EncodeRml(m_strings.text(info.title)));
				tabset->SetTab(static_cast<int>(i), std::move(tab));
				Rml::ElementPtr page = document->CreateElement("panel");
				page->SetAttribute("panel", info.id);
				Rml::Element* parent = page.get();
				tabset->SetPanel(static_cast<int>(i), std::move(page));
				Shown& content = m_shown[info.id];
				if (content.parked)
				{
					parent->AppendChild(std::move(content.parked));
				}
				else
				{
					content.element = parent->AppendChild(document->CreateElement("div"));
					content.element->SetClass("panel-content", true);
					if (info.create)
						content.content = info.create(*content.element);
				}
			}
			// What no longer shows here goes: what create returned first, then its element.
			for (auto& [id, content] : m_shown)
				if (content.parked)
				{
					content.content.reset();
					content.parked.reset();
					content.element = nullptr;
				}
			built = shown;
		}
		if (!shown.empty())
			tabset->SetActiveTab(static_cast<int>(activeTab(shown, window, zoneName)));
	}

	size_t Docking::activeTab(
		const std::vector<std::string>& shown, const std::string& window, const std::string& name) const
	{
		const Json* active = find(m_layout, {"windows", window, "zones", name, "active"});
		const auto it = active != nullptr && active->is_string()
			? std::find(shown.begin(), shown.end(), active->get<std::string>())
			: shown.end();
		return it == shown.end() ? 0 : static_cast<size_t>(it - shown.begin());
	}

	bool Docking::showing(const std::string& id) const
	{
		const Panel* info = panel(id);
		const auto shown = m_shown.find(id);
		if (info == nullptr || shown == m_shown.end() || shown->second.element == nullptr)
			return false;
		if (shown->second.window != 0)
			return true;
		const std::vector<std::string> tabs = shownTabs(info->window, info->zone);
		return visible(info->window, info->zone) && !tabs.empty() &&
			tabs[activeTab(tabs, info->window, info->zone)] == id;
	}

	// Closes the windows of panels that are docked again, or opens those of panels that left their zone.
	void Docking::applyFloating(bool open)
	{
		for (const Panel& panel : m_panels)
		{
			const Json* floating = find(m_layout, {"panels", panel.id, "floating"});
			// A panel of an app window that is closed, such as a mixer window's Visibility tab, waits for it.
			const bool closed = std::any_of(m_appWindows.begin(), m_appWindows.end(), [&panel](const AppWindow& window)
				{ return window.name == panel.window && window.setOpen && !window.open; });
			const bool alone = floating != nullptr && floating->is_boolean() && floating->get<bool>() && !closed;
			Shown& shown = m_shown[panel.id];
			if (!open && !alone && shown.window != 0)
			{
				const WindowId window = shown.window;
				shown = Shown{};
				m_shell.close(window);
			}
			else if (open && alone && shown.window == 0)
			{
				WindowSpec spec;
				spec.title = m_strings.text(panel.title);
				spec.size = g_panelWindowSize;
				spec.hidden = m_hiddenWindows;
				spec.bounds = savedBounds(find(m_layout, {"panels", panel.id}), g_panelWindowSize, m_shell.displays());
				try
				{
					const Window& window = m_shell.open(spec);
					Rml::ElementDocument* document = window.context().LoadDocument(m_panelWindow.generic_u8string());
					if (document == nullptr || document->GetElementById("panel-content") == nullptr)
					{
						m_shell.close(window.id());
						logging::error("Cannot load the panel window {}", m_panelWindow.u8string());
						continue;
					}
					document->Show();
					shown.window = window.id();
					fillPanelWindow(panel, shown, *document);
				}
				catch (const std::runtime_error& error)
				{
					logging::error("Cannot open a window for the panel {}: {}", panel.id, error.what());
				}
			}
		}
	}

	void Docking::applySectionDocuments(const std::string& window, Attached& attached)
	{
		std::vector<Rml::ElementDocument*> documents;
		if (auto* document = dynamic_cast<Rml::ElementDocument*>(attached.document.get()))
			documents.push_back(document);
		for (const auto& [id, shown] : m_shown)
			if (const Panel* info = panel(id); info != nullptr && info->window == window)
				if (auto* document = dynamic_cast<Rml::ElementDocument*>(shown.document.get()))
					documents.push_back(document);
		for (const auto& [id, shown] : m_stripShown)
			if (const Strip* info = strip(id); info != nullptr && info->window == window)
				if (auto* document = dynamic_cast<Rml::ElementDocument*>(shown.document.get()))
					documents.push_back(document);
		// The last document may teach a section the first one's pane didn't know yet.
		for (Rml::ElementDocument* document : documents)
			learnSections(attached, *document);
		for (Rml::ElementDocument* document : documents)
		{
			applySections(window, attached, *document);
			document->GetContext()->RequestNextUpdate(0);
		}
	}

	bool Docking::fillPanelWindow(const Panel& panel, Shown& shown, Rml::ElementDocument& document)
	{
		document.SetTitle(m_strings.text(panel.title));
		document.SetAttribute("panel", panel.id);
		listen(document, true);
		shown.document = document.GetObserverPtr();
		Rml::Element* content = document.GetElementById("panel-content");
		shown.element = content;
		if (content != nullptr && panel.create)
			shown.content = panel.create(*content);
		if (content != nullptr)
			arrangeSections(*content);
		return content != nullptr;
	}

	// Closes the windows of strips that dock again, or opens those of strips that float in a window of their own
	// (#1322): a top-level window that renders at its own monitor's scale, with the strip's bounds and monitor from
	// ui.layout, moved onto a connected one if its monitor is gone.
	void Docking::applyStrips(bool open)
	{
		for (const Strip& strip : m_strips)
		{
			const auto attached = m_windows.find(strip.window);
			if (attached == m_windows.end() || attached->second.document.get() == nullptr)
				continue;
			// A strip of an app window that is closed, such as a mixer window's, waits for it.
			const bool closed = std::any_of(m_appWindows.begin(), m_appWindows.end(), [&strip](const AppWindow& window)
				{ return window.name == strip.window && window.setOpen && !window.open; });
			const bool alone = strip.create && stripPlace(strip.window, strip.id) == "floating" &&
				visible(strip.window, strip.id) && !closed;
			StripShown& shown = m_stripShown[strip.id];
			if (!open && !alone && shown.window != 0)
			{
				const WindowId window = shown.window;
				shown = StripShown{};
				m_shell.close(window);
			}
			else if (open && alone && shown.window == 0)
			{
				WindowSpec spec;
				spec.title = m_strings.text(strip.title);
				spec.hidden = m_hiddenWindows;
				// Where it was last, on a connected monitor; without saved bounds as wide as its window and as high
				// as the strip was, centred.
				const Json* entry = find(m_layout, {"windows", strip.window, "strips", strip.id});
				spec.bounds = savedBounds(entry, g_stripWindowSize, m_shell.displays());
				if (!spec.bounds)
				{
					spec.size = g_stripWindowSize;
					for (const Window* host : m_shell.windows())
						if (&host->context() == attached->second.document->GetContext())
							spec.size.width = static_cast<int>(
								std::lround(static_cast<float>(host->pixelSize().width) / host->dpRatio()));
					if (const auto height = m_stripHeights.find(strip.window + "/" + strip.id);
						height != m_stripHeights.end() && height->second > 0.0F)
						spec.size.height = static_cast<int>(std::lround(height->second));
				}
				try
				{
					const Window& window = m_shell.open(spec);
					const std::filesystem::path stripWindow =
						std::filesystem::path(m_panelWindow).replace_filename("strip-window.rml");
					Rml::ElementDocument* document = window.context().LoadDocument(stripWindow.generic_u8string());
					if (document == nullptr || document->GetElementById("strip") == nullptr)
					{
						m_shell.close(window.id());
						logging::error("Cannot load the strip window {}", stripWindow.u8string());
						continue;
					}
					document->Show();
					shown.window = window.id();
					if (!fillStripWindow(strip, shown, *document))
						logging::warning("{} has no #strip now; the strip {} shows nothing until it docks",
							stripWindow.u8string(), strip.id);
				}
				catch (const std::runtime_error& error)
				{
					logging::error("Cannot open a window for the strip {}: {}", strip.id, error.what());
				}
			}
		}
	}

	bool Docking::fillStripWindow(const Strip& strip, StripShown& shown, Rml::ElementDocument& document)
	{
		auto attached = m_windows.find(strip.window);
		document.SetTitle(m_strings.text(strip.title));
		document.SetAttribute("strip", strip.id);
		listen(document, true);
		shown.document = document.GetObserverPtr();
		Rml::Element* content = document.GetElementById("strip");
		if (content == nullptr)
			return false;
		// The strip's own look and attributes, from its element in the docking window. Its context menu comes back
		// below, once the content may have made it.
		std::string ownMenu;
		if (attached != m_windows.end())
			if (const Rml::Element* docked = attached->second.document->QuerySelector("[strip=" + strip.id + "]"))
			{
				for (const auto& [name, value] : docked->GetAttributes())
				{
					if (name == "id")
						continue;
					if (name == "contextmenu")
						ownMenu = value.Get<Rml::String>();
					else
						content->SetAttribute(name, value);
				}
				content->SetClassNames(docked->GetClassNames());
				content->SetClass("strip", true);
				content->SetClass("hidden", false);
				// Its markup too, without the grip, for a strip whose fields are in the document, such as the status
				// line's; create can make its content again, as the transport bar's does.
				content->SetInnerRML(docked->GetInnerRML());
				if (Rml::Element* grip = content->GetFirstChild(); grip != nullptr && grip->IsClassSet("strip-grip"))
					content->RemoveChild(grip);
			}
		// The menus its content opens, its own window's (#1322), before the content is made, as the controls that
		// content makes, such as the toolbar's, look their menus up then; and afterwards, for the menus the content
		// makes itself, such as the transport bar's setup pane.
		const auto copyContentMenus = [&]
		{
			if (attached == m_windows.end())
				return;
			if (auto* source = dynamic_cast<Rml::ElementDocument*>(attached->second.document.get()))
				copyMenus(document, *source, *content);
		};
		copyContentMenus();
		if (strip.create)
			shown.content = strip.create(*content);
		copyContentMenus();
		// The strip's own context menu when its content has it, such as the transport bar's setup pane with the dock
		// items at its top, or a copy of the one in its docking window's document, such as the info line's setup pane;
		// the window's #strip-menu, which docks the strip, otherwise.
		if (!ownMenu.empty() && document.GetElementById(ownMenu) == nullptr && attached != m_windows.end())
			if (const Rml::Element* menu = attached->second.document->QuerySelector("#" + ownMenu))
			{
				Rml::ElementPtr copy = document.CreateElement(menu->GetTagName());
				for (const auto& [name, value] : menu->GetAttributes())
					copy->SetAttribute(name, value);
				copy->SetInnerRML(menu->GetInnerRML());
				document.AppendChild(std::move(copy));
			}
		if (Rml::Element* own = ownMenu.empty() ? nullptr : document.GetElementById(ownMenu))
		{
			addDockItems(*own, true, "floating", m_strings);
			content->SetAttribute("contextmenu", ownMenu);
		}
		else if (const Rml::Element* menu = document.GetElementById("strip-menu"))
		{
			content->SetAttribute("contextmenu", menu->GetId());
		}
		if (attached != m_windows.end())
		{
			// The sections the strip's create made there, in the user's order and hidden as ui.layout says.
			learnSections(attached->second, document);
			applySections(strip.window, attached->second, document);
		}
		// The containers that fit their sections to the window's room, as in a docking window (#1322).
		shown.fits.clear();
		for (Rml::Element* container : elements(document, "[fit=room]"))
			shown.fits.push_back(container->GetObserverPtr());
		for (Rml::Element* item : elements(document, "menuitem[strip-place]"))
			if (attribute(*item, "strip-place") == stripPlace(strip.window, strip.id))
				item->SetAttribute("checked", "");
			else
				item->RemoveAttribute("checked");
		document.GetContext()->RequestNextUpdate(0);
		return true;
	}

	// A menu that opens in a floating strip's window, a row high, gets the room it needs (#2443): the window grows
	// down, as far as its monitor's usable area goes, and up for the rest, and gets its bounds back once no menu is
	// open in it (fitSections). The menu opens where it would have: the window's pixels keep their place in it.
	void Docking::growStripWindow(const Rml::Element& menu, float bottom)
	{
		for (auto& [id, shown] : m_stripShown)
		{
			if (shown.window == 0 || shown.document.get() != menu.GetOwnerDocument())
				continue;
			const Window* window = m_shell.find(shown.window);
			const Rect bounds = m_shell.bounds(shown.window);
			const float pixels = window != nullptr ? static_cast<float>(window->context().GetDimensions().y) : 0.0F;
			if (pixels <= 0.0F || bounds.height <= 0 || bottom <= pixels)
				return;
			Rect grown = bounds;
			grown.height = static_cast<int>(std::ceil(bottom * static_cast<float>(bounds.height) / pixels));
			const std::vector<Display> displays = m_shell.displays();
			if (const Display* display = displayOf(bounds, displays))
			{
				const Rect& usable = display->usable;
				grown.height = std::min(grown.height, usable.height);
				grown.y = std::max(usable.y, std::min(bounds.y, usable.y + usable.height - grown.height));
			}
			if (!shown.normal)
				shown.normal = bounds;
			m_shell.setBounds(shown.window, grown);
			return;
		}
	}

	Rect Docking::stripBounds(const StripShown& shown) const
	{
		return shown.normal ? *shown.normal : m_shell.bounds(shown.window);
	}

	void Docking::reload(Rml::ElementDocument& old, Rml::ElementDocument& loaded)
	{
		const auto attached =
			std::find_if(m_windows.begin(), m_windows.end(), [&old](const std::pair<const std::string, Attached>& entry)
				{ return entry.second.document.get() == &old; });
		if (attached != m_windows.end())
		{
			// What the panels docked there filled goes first, what create returned before its element.
			for (auto& [id, shown] : m_shown)
				if (shown.window == 0 && shown.element != nullptr && shown.element->GetOwnerDocument() == &old)
				{
					shown.content.reset();
					shown.element = nullptr;
				}
			attach(attached->first, loaded);
			return;
		}
		for (auto& [id, shown] : m_shown)
			if (shown.document.get() == &old)
			{
				listen(old, false);
				shown.content.reset();
				shown.element = nullptr;
				const Panel* info = panel(id);
				if (info != nullptr && !fillPanelWindow(*info, shown, loaded))
					logging::warning("{} has no #panel-content now; the panel {} shows nothing until it docks",
						m_panelWindow.u8string(), id);
				return;
			}
		// A floating strip's window loaded again.
		for (auto& [id, shown] : m_stripShown)
			if (shown.document.get() == &old)
			{
				listen(old, false);
				shown.content.reset();
				const Strip* info = strip(id);
				if (info != nullptr && !fillStripWindow(*info, shown, loaded))
					logging::warning(
						"the strip window has no #strip now; the strip {} shows nothing until it docks", id);
				return;
			}
	}

	bool Docking::focusZone(Rml::Element& from, int step)
	{
		Rml::ElementDocument* document = from.GetOwnerDocument();
		if (document == nullptr)
			return false;
		const auto rank = [](const Rml::Element* zone)
		{
			const std::string name = attribute(*zone, "zone");
			return std::find(g_zoneOrder.begin(), g_zoneOrder.end(), name) - g_zoneOrder.begin();
		};
		std::vector<Rml::Element*> zones = elements(*document, "[zone]");
		zones.erase(std::remove_if(zones.begin(), zones.end(),
						[&rank](const Rml::Element* zone)
						{
							return zone->IsClassSet("hidden") ||
								rank(zone) == static_cast<std::ptrdiff_t>(g_zoneOrder.size());
						}),
			zones.end());
		if (zones.empty())
			return false;
		std::sort(zones.begin(), zones.end(),
			[&rank](const Rml::Element* a, const Rml::Element* b) { return rank(a) < rank(b); });
		// Outside the zones, e.g. on the toolbar, which belongs to the focus zone project, as in the project zone.
		const auto at = std::find(zones.begin(), zones.end(), closestWith(&from, "zone"));
		const auto count = static_cast<std::ptrdiff_t>(zones.size());
		const std::ptrdiff_t index = at == zones.end() ? 0 : at - zones.begin();
		return focusIn(*zones[static_cast<size_t>((((index + step) % count) + count) % count)]);
	}

	bool Docking::focusIn(Rml::Element& zone)
	{
		Rml::Element* control = &zone;
		if (const auto last = m_lastFocus.find(windowOf(zone) + "/" + attribute(zone, "zone"));
			last != m_lastFocus.end())
			if (Rml::Element* remembered = last->second.get(); remembered != nullptr && usable(zone, *remembered))
				control = remembered;
		if (control == &zone)
			if (const std::string main = attribute(zone, "maincontrol"); !main.empty())
				if (Rml::Element* found = zone.QuerySelector(main); found != nullptr && usable(zone, *found))
					control = found;
		return control->Focus(true) || (control != &zone && zone.Focus(true));
	}

	bool Docking::focus(const std::string& window, const std::string& name)
	{
		Rml::Element* zone = element(window, "[zone=" + name + "]");
		return zone != nullptr && visible(window, name) && !zone->IsClassSet("hidden") && focusIn(*zone);
	}

	bool Docking::pressTab(Rml::Element& target, const Rml::Event& event)
	{
		if (m_keys == nullptr)
			return false;
		const auto held = [&event](const char* name, int modifier)
		{ return event.GetParameter(name, false) ? modifier : 0; };
		const KeyPress keys{Rml::Input::KI_TAB,
			held("ctrl_key", Rml::Input::KM_CTRL) | held("shift_key", Rml::Input::KM_SHIFT) |
				held("alt_key", Rml::Input::KM_ALT) | held("meta_key", Rml::Input::KM_META)};
		for (Window* window : m_shell.windows())
			if (&window->context() == target.GetContext())
				return m_keys->press(*window, keys);
		return false;
	}

	void Docking::later(std::function<void()> change)
	{
		m_shell.post(
			[alive = std::weak_ptr<bool>(m_alive), change = std::move(change)]
			{
				if (!alive.expired())
					change();
			});
	}

	// From the documents' events. What changes the documents waits for the shell's next step, since elements must not
	// go while their events are handled. A document loaded again is the exception: its panels' contents must go while
	// it is still there, and they and the new document are off the event's path.
	void Docking::ProcessEvent(Rml::Event& event)
	{
		Rml::Element* target = event.GetTargetElement();
		if (target == nullptr)
			return;
		if (event.GetType() == m_reloadEvent)
		{
			// Only another document of the same context takes its place, whatever pointer the event has.
			auto* old = dynamic_cast<Rml::ElementDocument*>(target);
			Rml::Context* context = target->GetContext();
			const void* named = event.GetParameter<void*>("document", nullptr);
			for (int i = 0; old != nullptr && context != nullptr && i < context->GetNumDocuments(); ++i)
				if (Rml::ElementDocument* loaded = context->GetDocument(i); loaded != old && loaded == named)
				{
					reload(*old, *loaded);
					break;
				}
			return;
		}
		if (event.GetType() == m_menuOpenEvent)
		{
			growStripWindow(*target, event.GetParameter("bottom", 0.0F));
			return;
		}
		if (event.GetType() == m_sectionsEvent)
		{
			arrangeSections(*target);
			return;
		}
		if (event.GetType() == m_closeEvent)
		{
			if (target->GetOwnerDocument() == m_presetDialog.get())
				presetDialogClosed(event);
			return;
		}
		std::string window = windowOf(*target);
		if (window.empty())
			for (const char* setup : {"setup", "setup-presets", "setup-preset-save", "setup-all", "setup-reset"})
				if (closestWith(target, setup) != nullptr)
				{
					window = sectionWindowOf(*target);
					break;
				}
		// The window's drop indicator for a strip dragged by its grip, null for anything else (#1322).
		const auto stripDrop = [this, target, &window]() -> Rml::Element*
		{
			const auto attached = m_windows.find(window);
			return target->IsClassSet("strip-grip") && attached != m_windows.end() ? attached->second.stripDrop.get()
																				   : nullptr;
		};
		switch (event.GetId())
		{
		case Rml::EventId::Focus:
		{
			const Rml::Element* area = closestWith(target, "zone");
			if (area != nullptr && area != target && !window.empty())
			{
				// Every element around the control gets the event too, in any order: the control in them stays.
				Rml::ObserverPtr<Rml::Element>& last = m_lastFocus[window + "/" + attribute(*area, "zone")];
				if (!last || !target->Contains(last.get()))
					last = target->GetObserverPtr();
			}
			if (Rml::ElementDocument* document = target->GetOwnerDocument())
				for (Rml::Element* other : elements(*document, "[zone]"))
					if (other != nullptr)
						other->SetClass("focused", other == area);
			break;
		}
		case Rml::EventId::Change:
			if (target->HasAttribute("toggle") && !window.empty())
			{
				later([this, window = std::move(window), name = attribute(*target, "toggle"),
						  on = event.GetParameter("value", false)] { setVisible(window, name, on); });
			}
			else if (const Rml::Element* pane = closestWith(target, "setup");
				pane != nullptr && target->HasAttribute("setup-section") && !window.empty())
			{
				later([this, window = std::move(window), set = attribute(*pane, "setup"),
						  id = attribute(*target, "setup-section"), on = event.GetParameter("value", false)]
					{ setSectionHidden(window, set, id, !on); });
			}
			else if (target->HasAttribute("tab"))
			{
				later([this, id = attribute(*target, "tab"), on = event.GetParameter("value", false)]
					{ setTabHidden(id, !on); });
			}
			else if (target->GetTagName() == "splitter" && target->HasAttribute("for") && !window.empty())
			{
				if (Json* entry = size(window, attribute(*target, "for")))
					*entry = event.GetParameter("value", 0.0F); // saved on dragend
			}
			break;
		case Rml::EventId::Dragstart:
		case Rml::EventId::Drag:
			// A movable strip dragged by its grip: the drop indicator shows at the window's edge the pointer is nearer,
			// its top or its bottom (#1322).
			if (target->GetContext() != nullptr)
				if (Rml::Element* drop = stripDrop())
				{
					const bool top = event.GetParameter("mouse_y", 0) * 2 < target->GetContext()->GetDimensions().y;
					drop->SetClass("top", top);
					drop->SetClass("bottom", !top);
					drop->SetClass("hidden", false);
				}
			break;
		case Rml::EventId::Dragend:
			if (target->GetTagName() == "splitter" && target->HasAttribute("for"))
			{
				save();
			}
			else if (target->GetTagName() == "tab" || target->HasAttribute("setup-section"))
			{
				setPointer(*target, "");
			}
			else if (Rml::Element* drop = stripDrop();
				drop != nullptr && !drop->IsClassSet("hidden") && target->GetParentNode() != nullptr)
			{
				// Dropped: the strip docks where the indicator showed.
				drop->SetClass("hidden", true);
				later([this, window = std::move(window), name = attribute(*target->GetParentNode(), "strip"),
						  place = std::string(drop->IsClassSet("top") ? "top" : "bottom")]
					{ setStripPlace(window, name, place); });
			}
			break;
		case Rml::EventId::Dragmove:
			// A dragged tab or section button shows the not-allowed pointer where its drop does nothing
			// (docs/features/pointers.md).
			if (auto* dragged = static_cast<Rml::Element*>(event.GetParameter<void*>("drag_element", nullptr));
				dragged != nullptr && (dragged->GetTagName() == "tab" || dragged->HasAttribute("setup-section")))
				setPointer(*dragged, takesDrop(*dragged, target) ? "" : "no-drop");
			break;
		case Rml::EventId::Dblclick:
			// A zone's splitter hides it; an element that isn't a zone, such as the track list, stays.
			if (const Rml::Element* splitter = closestWith(target, "for"); splitter != nullptr &&
				splitter->GetTagName() == "splitter" && !window.empty() &&
				element(window, "[zone=" + attribute(*splitter, "for") + "]") != nullptr)
				later([this, window = std::move(window), name = attribute(*splitter, "for")]
					{ setVisible(window, name, false); });
			break;
		case Rml::EventId::Click:
			if (const Rml::Element* item = closestWith(target, "action");
				item != nullptr && attribute(*item, "action") == "float")
			{
				// The tab right-clicked, or the zone's active one.
				std::string id = m_contextTab;
				if (const Rml::Element* tab = element(window, "[zone=" + attribute(*item, "tabs") + "] tab:selected");
					id.empty() && tab != nullptr)
					id = attribute(*tab, "panel");
				later([this, id] { setFloating(id, true); });
			}
			else if (const Rml::Element* reset = closestWith(target, "setup-reset");
				reset != nullptr && !window.empty())
			{
				later([this, window = std::move(window), set = attribute(*reset, "setup-reset")]
					{ resetSections(window, set); });
			}
			else if (const Rml::Element* list = closestWith(target, "setup-presets");
				list != nullptr && !window.empty())
			{
				if (const Rml::Element* preset = closestWith(target, "setup-preset"))
					later([this, window = std::move(window), set = attribute(*list, "setup-presets"),
							  name = attribute(*preset, "setup-preset")] { recallPreset(window, set, name); });
			}
			else if (const Rml::Element* saving = closestWith(target, "setup-preset-save");
				saving != nullptr && !window.empty() && !saving->HasAttribute("disabled"))
			{
				later(
					[this, document = target->GetOwnerDocument()->GetObserverPtr(), window = std::move(window),
						set = attribute(*saving, "setup-preset-save")]
					{
						const Rml::Element* pane = document.get();
						// A floating strip's window (#1322) is only as high as the strip: the dialog opens in its
						// docking window.
						if (const auto attached = m_windows.find(window); pane != nullptr &&
							pane->HasAttribute("strip") && attached != m_windows.end() &&
							attached->second.document.get() != nullptr)
							pane = attached->second.document.get();
						if (pane != nullptr && pane->GetContext() != nullptr)
							openPresetDialog(*pane->GetContext(), window, set);
					});
			}
			else if (const Rml::Element* all = closestWith(target, "setup-all"); all != nullptr && !window.empty())
			{
				later([this, window = std::move(window), set = attribute(*all, "setup-all")]
					{ showAllSections(window, set); });
			}
			else if (const Rml::Element* button = closestWith(target, "id");
				button != nullptr && button->GetId() == "dock")
			{
				later([this, id = attribute(*target->GetOwnerDocument(), "panel")] { setFloating(id, false); });
			}
			// A strip's context menu item that docks it at the window's top or bottom, or floats it (#1322).
			else if (const Rml::Element* dockItem = closestWith(target, "strip-place");
				dockItem != nullptr && !window.empty())
			{
				const Rml::Element* menu = target;
				while (menu != nullptr && menu->GetTagName() != "menu")
					menu = menu->GetParentNode();
				const Rml::Element* stripElement = menu != nullptr && !menu->GetId().empty()
					? target->GetOwnerDocument()->QuerySelector("[strip][contextmenu=" + menu->GetId() + "]")
					: nullptr;
				if (stripElement != nullptr)
					later([this, window = std::move(window), name = attribute(*stripElement, "strip"),
							  place = attribute(*dockItem, "strip-place")] { setStripPlace(window, name, place); });
			}
			else if (const Rml::Element* hider = closestWith(target, "hide"); hider != nullptr && !window.empty())
			{
				later([this, window = std::move(window), name = attribute(*hider, "hide")]
					{ setVisible(window, name, false); });
			}
			break;
		case Rml::EventId::Mousedown:
			if (event.GetParameter("button", 0) == 1)
			{
				const Rml::Element* tab = closestWith(target, "panel");
				m_contextTab = tab != nullptr && tab->GetTagName() == "tab" ? attribute(*tab, "panel") : std::string();
			}
			break;
		case Rml::EventId::Dragdrop:
		{
			const Rml::Element* onto = closestWith(target, "panel");
			const auto* dragged = static_cast<Rml::Element*>(event.GetParameter<void*>("drag_element", nullptr));
			if (onto != nullptr && dragged != nullptr && onto->GetTagName() == "tab" && dragged->GetTagName() == "tab")
				later([this, id = attribute(*dragged, "panel"), before = attribute(*onto, "panel")]
					{ moveTab(id, before); });
			const Rml::Element* item = closestWith(target, "setup-section");
			const Rml::Element* pane = closestWith(target, "setup");
			if (item != nullptr && pane != nullptr && dragged != nullptr && dragged->HasAttribute("setup-section") &&
				!window.empty())
				later([this, window = std::move(window), set = attribute(*pane, "setup"),
						  id = attribute(*dragged, "setup-section"), before = attribute(*item, "setup-section")]
					{ moveSection(window, set, id, before); });
			break;
		}
		case Rml::EventId::Keydown:
		{
			// Tab runs its key command (Focus Next and Previous: the next and previous zone, unless the user bound the
			// key to another command) before the document moves between its controls. Only in a docking window: a
			// panel in a window of its own has no zones, and Tab moves between its controls there.
			const int key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
			if (key == Rml::Input::KI_TAB && !window.empty() && !keepsTab(*target) && pressTab(*target, event))
				event.StopPropagation();
			// Alt+Up and Alt+Down move the focused section button of a setup pane, and its section, one place, as a
			// drag does. The button keeps the focus, which moving it in the document takes.
			Rml::Element* pane = closestWith(target, "setup");
			if ((key == Rml::Input::KI_UP || key == Rml::Input::KI_DOWN) && event.GetParameter("alt_key", false) &&
				pane != nullptr && target->HasAttribute("setup-section") && !window.empty())
			{
				event.StopPropagation(); // the menu's Up and Down would move the focus
				const std::string set = attribute(*pane, "setup");
				const std::string id = attribute(*target, "setup-section");
				const std::vector<std::string> order = sections(window, set);
				const auto at = std::find(order.begin(), order.end(), id);
				if (at == order.end() || (key == Rml::Input::KI_UP ? at == order.begin() : at + 1 == order.end()))
					break;
				later(
					[this, window = std::move(window), set, id,
						before = key == Rml::Input::KI_UP ? *(at - 1) : *(at + 1), pane = pane->GetObserverPtr()]
					{
						moveSection(window, set, id, before);
						if (Rml::Element* list = pane.get())
							if (Rml::Element* item = list->QuerySelector("[setup-section=" + id + "]"))
								item->Focus(true);
					});
			}
			break;
		}
		case Rml::EventId::Tabchange:
		{
			const Rml::Element* area = closestWith(target, "zone");
			if (area == nullptr || window.empty())
				break;
			const std::string name = attribute(*area, "zone");
			const std::vector<std::string>& built = m_windows[window].tabs[name];
			const int index = event.GetParameter("tab_index", 0);
			if (index >= 0 && static_cast<size_t>(index) < built.size())
			{
				const Json* active = find(m_layout, {"windows", window, "zones", name, "active"});
				if (active == nullptr || *active != built[static_cast<size_t>(index)])
				{
					zone(window, name)["active"] = built[static_cast<size_t>(index)];
					save();
				}
			}
			break;
		}
		default:
			break;
		}
	}
}
