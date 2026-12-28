// SPDX-License-Identifier: GPL-3.0-or-later
// The widgets that pop up (ui/widgets.h): menus and context menus, tooltips and dialogs.
#include "ui/widgets.h"

#include "ui/elementinfo.h"
#include "ui/keycommands.h"
#include "ui/rmlui.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/Plugin.h>
#include <RmlUi/Core/StringUtilities.h>
#include <RmlUi/Core/SystemInterface.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gnubase::ui
{
	namespace
	{
		using widgets::format;
		using widgets::Listener;

		// How long the mouse rests on an element before its tooltip shows, in seconds.
		constexpr double g_tooltipDelay = 0.6;
		// How long the value of a widget changed with the keyboard stays once the key is up, in seconds.
		constexpr double g_readoutLinger = 1.0;
		// How far below the mouse a tooltip shows, in dp.
		constexpr float g_tooltipOffset = 20.0F;
		// How far below a widget that the keyboard changes its value shows, in dp.
		constexpr float g_readoutGap = 4.0F;
		// How long a notification shows, in seconds, unless it says.
		constexpr double g_notificationDuration = 1.5;

		// The element or its nearest ancestor with the attribute, or null.
		Rml::Element* closestWith(Rml::Element* element, const char* attribute)
		{
			while (element != nullptr && !element->HasAttribute(attribute))
				element = element->GetParentNode();
			return element;
		}

		// The element or its nearest ancestor with the tag, below the end; null if there is none.
		Rml::Element* closestTag(Rml::Element* element, const std::string& tag, const Rml::Element* end = nullptr)
		{
			while (element != nullptr && element != end && element->GetTagName() != tag)
				element = element->GetParentNode();
			return element != end ? element : nullptr;
		}

		double now()
		{
			return Rml::GetSystemInterface()->GetElapsedTime();
		}

		// Moves an absolutely positioned popup to a point in the window's pixels.
		void moveTo(Rml::Element& popup, Rml::Vector2f at)
		{
			Rml::Element* parent = popup.GetOffsetParent();
			const Rml::Vector2f origin =
				parent != nullptr ? parent->GetAbsoluteOffset(Rml::BoxArea::Padding) : Rml::Vector2f(0.0F, 0.0F);
			popup.SetProperty("left", format(at.x - origin.x) + "px");
			popup.SetProperty("top", format(at.y - origin.y) + "px");
		}

		// The point, moved so that a popup of that size there lies inside the window.
		Rml::Vector2f inside(Rml::Element& popup, Rml::Vector2f at)
		{
			const Rml::Vector2f size = popup.GetBox().GetSize(Rml::BoxArea::Border);
			const Rml::Vector2f window(popup.GetContext()->GetDimensions());
			return {
				std::max(0.0F, std::min(at.x, window.x - size.x)), std::max(0.0F, std::min(at.y, window.y - size.y))};
		}

		// A popup taller than the window, a menu or a dialog, gets .scrolls, which makes it as tall as the window and
		// scrolls what it holds, until that fits again (#1933). Whether that changed.
		bool fitHeight(Rml::Element& popup)
		{
			const Rml::Box& box = popup.GetBox();
			const float window = static_cast<float>(popup.GetContext()->GetDimensions().y);
			const float borders = box.GetEdge(Rml::BoxArea::Border, Rml::BoxEdge::Top) +
				box.GetEdge(Rml::BoxArea::Border, Rml::BoxEdge::Bottom);
			const bool was = popup.IsClassSet("scrolls");
			const bool scrolls =
				was ? popup.GetScrollHeight() + borders > window : box.GetSize(Rml::BoxArea::Border).y > window;
			if (scrolls == was)
				return false;
			popup.SetClass("scrolls", scrolls);
			return true;
		}

		// What an element stands for: its and its ancestors' tags and attributes, but for those of its state and look
		// (class, style) and of a value that can change in it.
		std::string pathOf(const Rml::Element& element)
		{
			std::string path;
			for (const Rml::Element* each = &element; each != nullptr; each = each->GetParentNode())
			{
				std::map<Rml::String, Rml::String> sorted;
				for (const auto& [name, value] : each->GetAttributes())
					if (name != "class" && name != "style" && name != "value")
						sorted[name] = value.Get<Rml::String>();
				path += each->GetTagName();
				for (const auto& [name, value] : sorted)
					path.append(" ").append(name).append("=").append(value);
				path += '\n';
			}
			return path;
		}

		// Whether the element is the ancestor or inside it.
		bool contains(const Rml::Element& ancestor, const Rml::Element* element)
		{
			while (element != nullptr && element != &ancestor)
				element = element->GetParentNode();
			return element != nullptr;
		}

		// An element that had the focus and what it was in, innermost first, up to its document: as they were, since an
		// element taken out of its document has no ancestors any more. Observers, so that one that is destroyed, or
		// whose document reloads, is null.
		using FocusPath = std::vector<Rml::ObserverPtr<Rml::Element>>;

		// The path of the element with the focus, empty without one. A button that opens a menu and what is in it are
		// left out: Space and Enter there would open the menu again.
		FocusPath focusPath(Rml::Element* focused)
		{
			FocusPath path;
			if (const Rml::Element* button = closestWith(focused, "menu"))
				focused = button->GetParentNode();
			if (focused == nullptr || focused->GetOwnerDocument() == nullptr)
				return path;
			const Rml::Element* document = focused->GetOwnerDocument();
			for (Rml::Element* each = focused; each != nullptr; each = each->GetParentNode())
			{
				path.push_back(each->GetObserverPtr());
				if (each == document)
					break;
			}
			return path;
		}

		// The modal document in front of the context's others, such as a dialog, or null.
		Rml::ElementDocument* topmostModal(Rml::Context& context)
		{
			for (int i = context.GetNumDocuments() - 1; i >= 0; --i)
				if (Rml::ElementDocument* document = context.GetDocument(i); document != nullptr && document->IsModal())
					return document;
			return nullptr;
		}

		class Menu;

		// The menu whose id the button's menu attribute names, or null.
		Menu* menuOf(const Rml::Element& button);

		// The titles of a <menubar>: its elements with a menu attribute, in order.
		Rml::ElementList titlesOf(Rml::Element& bar)
		{
			Rml::ElementList titles;
			bar.QuerySelectorAll(titles, "[menu]");
			return titles;
		}

		// Whether the menu bar's title can open its menu: it is shown and not disabled.
		bool opens(const Rml::Element& title)
		{
			return !title.HasAttribute("disabled") && title.IsVisible() && menuOf(title) != nullptr;
		}

		// <menu>: <menuitem>s and <menuseparator>s, hidden until it opens: at the mouse on a right click on an element
		// whose contextmenu attribute names the menu by id, or under a button whose menu attribute names it. A menu
		// inside an item is its submenu, shown while the mouse is over the item or once Right opened it; its item
		// shows a .menu-arrow part. A click on an item without a submenu closes the menu, as do Escape and a click
		// outside it. Up and Down move the focus between the shown items, in a menu without any, such as a setup pane
		// of toggle buttons, between its controls; Tab and Shift+Tab also to its other controls, such as a search
		// field, round the ends without leaving the menu; Enter clicks the focused item,
		// Right opens the focused item's submenu and Left closes a submenu; in a menu of a <menubar>'s title, Right and
		// Left otherwise open the next and previous title's menu. An open menu has the state class .open.
		class Menu final : public Rml::Element
		{
		public:
			using Rml::Element::Element;

			// Opens the menu at a point in the window's pixels, inside the window. Items that come or go while it is
			// open keep it inside the window (OnUpdate).
			void open(Rml::Vector2f at)
			{
				m_button.reset();
				remember();
				addArrows(*this);
				SetClass("open", true);
				SetClass("scrolls", false); // its whole height, for the room it asks for
				m_at = at;
				m_opened = at;
				m_settling = true;
				moveTo(*this, at);
				// Before the update: a new focus, like a menu that shows, has RmlUi style the whole document anew, once
				// for both this way (#3175).
				Focus();
				GetOwnerDocument()->UpdateDocument(); // for the menu's size
				// The room it needs where it opens, which its window may give it by growing, as a floating strip's
				// does (#2443).
				Rml::Dictionary room;
				room["bottom"] = at.y + GetBox().GetSize(Rml::BoxArea::Border).y;
				DispatchEvent(g_menuOpenEvent, room);
				m_window = window();
				if (fitHeight(*this))
					GetOwnerDocument()->UpdateDocument();
				moveTo(*this, inside(*this, at));
			}

			// Opens the menu under its button. A press on the button took the focus from what pressedFrom has, if it
			// isn't null: the menu gives it back there, not to the button (#3048).
			void openUnder(Rml::Element& button, const FocusPath* pressedFrom = nullptr)
			{
				const bool wasOpen = IsClassSet("open");
				open(button.GetAbsoluteOffset(Rml::BoxArea::Border) +
					Rml::Vector2f(0.0F, button.GetBox().GetSize(Rml::BoxArea::Border).y));
				m_button = button.GetObserverPtr();
				m_buttonPath = pathOf(button);
				if (pressedFrom != nullptr && !wasOpen)
					m_before = *pressedFrom;
			}

			// Opens the menu under its title in place of the open menu of another title. The focus goes from that menu
			// right to this one, which gives it back where that would have: giving it back in between would style and
			// lay out the document twice more (#3175).
			void openInstead(Menu& open, Rml::Element& title)
			{
				FocusPath before = std::exchange(open.m_before, {});
				open.hide();
				openUnder(title);
				m_before = std::move(before);
			}

			// Whether the menu is open under the button: of the buttons that share a menu, such as the list editor's
			// cells, a click on another one opens it under that one (#1688). A button that a render made anew while
			// the menu was open is the one it opened under where it stands for the same, by its and its ancestors'
			// attributes (#1799).
			bool openedUnder(const Rml::Element& button) const
			{
				return IsClassSet("open") &&
					(m_button.get() == &button || (!m_button && m_buttonPath == pathOf(button)));
			}

			// What had the focus before the menu opened, for another menu's button pressed while this one is open.
			const FocusPath& before() const { return m_before; }

			// Closes the menu for a click on its button, which may be made anew since the menu opened under it.
			void closeFrom(Rml::Element& button)
			{
				m_button = button.GetObserverPtr();
				close();
			}

			// Closes the menu and the submenus that keys opened in it. The focus doesn't stay on a hidden item: it goes
			// to a submenu's item, or else back to where it was before the menu opened (giveBack), also from the button
			// whose press took it. What took the focus meanwhile keeps it, such as the dialog that an item opened, or
			// the element that a click elsewhere hit.
			void close()
			{
				hide();
				const FocusPath before = std::exchange(m_before, {});
				if (GetContext() == nullptr)
					return;
				const Rml::Element* focused = GetContext()->GetFocusElement();
				if (contains(*this, focused))
				{
					if (Rml::Element* item = GetParentNode(); item != nullptr && item->GetTagName() == "menuitem")
					{
						item->Focus();
					}
					else
					{
						// The item's command may have hidden what had the focus, which shows only once updated.
						GetOwnerDocument()->UpdateDocument();
						giveBack(before);
					}
				}
				else if (const Rml::Element* button = m_button.get(); button != nullptr && !before.empty() &&
					!button->IsClassSet("editing") && contains(*button, focused))
				{
					giveBack(before);
				}
				else if (!before.empty() && (focused == nullptr || focused->GetOwnerDocument() != GetOwnerDocument()))
				{
					// Another document has the focus, such as a dialog that the item opened: the menu gives it back
					// when that closes (giveBackLater).
					m_later = Later{before, {}};
					if (focused != nullptr && focused->GetOwnerDocument() != nullptr)
						m_later->dialog = focused->GetOwnerDocument()->GetObserverPtr();
				}
			}

			// The mouse is over one of the menu's items: the submenus that keys opened in its other items close.
			void hover(const Rml::Element& item)
			{
				outermost().SetClass("keys", false);
				for (int i = 0; i < GetNumChildren(); ++i)
					if (GetChild(i) != &item)
						if (Menu* submenu = submenuOf(*GetChild(i)))
							submenu->close();
			}

			// Input came after the menu opened: the items that the opening input filled in are laid out and place the
			// menu from where it opened, and from now on it stays where it is while it fits (OnUpdate).
			void settle()
			{
				if (!m_settling || !m_at)
					return;
				GetOwnerDocument()->UpdateDocument();
				m_settling = false;
				m_at = inside(*this, *m_at);
			}

			// Focuses the first item that isn't disabled, for a menu that keys opened; false if there is none.
			bool focusFirst() { return moveFocus(1); }

			// The mouse moved within the menu: it shows the submenus of the items it is over again, which the keys
			// had taken over (the class .keys).
			void moved() { outermost().SetClass("keys", false); }

			// Gives the items with a submenu, in the menu and in its submenus, their arrow once.
			static void addArrows(Rml::Element& menu)
			{
				for (int i = 0; i < menu.GetNumChildren(); ++i)
				{
					Rml::Element* item = menu.GetChild(i);
					Menu* submenu = item->GetTagName() == "menuitem" ? submenuOf(*item) : nullptr;
					if (submenu == nullptr)
						continue;
					addArrows(*submenu);
					Rml::ElementList arrows;
					item->GetElementsByClassName(arrows, "menu-arrow");
					if (std::none_of(arrows.begin(), arrows.end(),
							[item](const Rml::Element* arrow) { return arrow->GetParentNode() == item; }))
						// First, so that it floats right of the item's text.
						item->InsertBefore(item->GetOwnerDocument()->CreateElement("span"), item->GetFirstChild())
							->SetClass("menu-arrow", true);
				}
			}

			// The menu's innermost submenu that keys opened, or null; with how deep it is in depth.
			Menu* innermostOpen(int& depth)
			{
				Menu* found = nullptr;
				depth = 0;
				Rml::ElementList open;
				QuerySelectorAll(open, "menu.open");
				for (Rml::Element* element : open)
					if (auto* submenu = dynamic_cast<Menu*>(element); submenu != nullptr && submenu != this)
					{
						int level = 0;
						for (const Rml::Element* up = submenu; up != nullptr && up != this; up = up->GetParentNode())
							level += dynamic_cast<const Menu*>(up) != nullptr ? 1 : 0;
						if (level > depth)
						{
							depth = level;
							found = submenu;
						}
					}
				return found;
			}

			void ProcessDefaultAction(Rml::Event& event) override
			{
				Rml::Element::ProcessDefaultAction(event);
				if (event == Rml::EventId::Click)
				{
					Rml::Element* item = closestTag(event.GetTargetElement(), "menuitem", this);
					if (item != nullptr && !item->HasAttribute("disabled") && item->QuerySelector("menu") == nullptr)
						close(); // every menu the click bubbles through closes
				}
				else if (event == Rml::EventId::Keydown && IsClassSet("open"))
				{
					const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
					if (key == Rml::Input::KI_DOWN || key == Rml::Input::KI_UP)
						moveFocus(key == Rml::Input::KI_DOWN ? 1 : -1);
					else if (key == Rml::Input::KI_TAB) // instead of the document's, which leaves the menu (#524)
						moveFocus(event.GetParameter("shift_key", false) ? -1 : 1, true);
					else if (key == Rml::Input::KI_RIGHT)
						right();
					else if (key == Rml::Input::KI_LEFT)
						left();
					else
						return;
					outermost().SetClass("keys", true); // the keys have the menu now, not the mouse
					event.StopPropagation();            // the keys stay in the open menu
				}
			}

		protected:
			// An open menu whose size changed moves inside the window again: from where it opened for the items that
			// the opening input filled in, as a lane's context menu's for the lane's type, so that one that shrinks
			// goes back to the mouse; after the next input (settle) from where it is, so that one whose search leaves
			// items out doesn't jump. The layout tries sizes before the one it ends with, so the menu moves in the next
			// update, which it asks for.
			void OnResize() override
			{
				Rml::Element::OnResize();
				if (GetContext() == nullptr)
					return;
				if (m_at && IsClassSet("open"))
					m_resized = true;
				GetContext()->RequestNextUpdate(0.0); // for a submenu too, which moves in the next update
			}

			// A shown menu taller than the window scrolls, and a shown submenu moves where it fits (#1933).
			void OnUpdate() override
			{
				Rml::Element::OnUpdate();
				if (m_later && GetContext() != nullptr && giveBackLater(*m_later))
					m_later.reset();
				if (GetContext() != nullptr && IsVisible(true))
				{
					if (fitHeight(*this))
						GetContext()->RequestNextUpdate(0.0);
					if (Rml::Element* item = GetParentNode(); item != nullptr && item->GetTagName() == "menuitem")
						placeBeside(*item);
				}
				// Its window's size changed while it is open, as a floating strip's window that grows for it on a
				// window system that sizes windows later (#2443): it goes back to where it opened, inside the window,
				// in the next update, once laid out at the size it has there.
				if (m_at && IsClassSet("open") && window() != m_window)
				{
					m_window = window();
					m_at = m_opened;
					m_resized = true;
					GetContext()->RequestNextUpdate(0.0);
					return;
				}
				if (!std::exchange(m_resized, false) || !m_at || !IsClassSet("open"))
					return;
				const Rml::Vector2f at = inside(*this, *m_at);
				if (!m_settling)
					m_at = at;
				moveTo(*this, at);
			}

		private:
			// Where the focus goes back to once the dialog that an item opened is gone.
			struct Later
			{
				FocusPath path;
				Rml::ObserverPtr<Rml::Element> dialog; // its document
			};

			// Gives the focus to the innermost element of the path that is still there and can take it: the one that
			// had it, or without that what it was in, so that its focus zone keeps the keys; or else to the document.
			// From a docking zone that hid it goes to the main zone, as when a key command hides the zone.
			void giveBack(const FocusPath& path)
			{
				for (const Rml::ObserverPtr<Rml::Element>& each : path)
				{
					Rml::Element* element = each.get();
					if (element == nullptr || element->GetContext() != GetContext())
						continue;
					const bool shown = element->IsVisible(true);
					if (shown && !element->HasAttribute("disabled") && element->Focus())
						return;
					if (!shown && element->HasAttribute("zone"))
						if (Rml::Element* main = element->GetOwnerDocument()->QuerySelector("[zone=main]");
							main != nullptr && main->IsVisible(true) && main->Focus())
							return;
				}
				GetOwnerDocument()->Focus();
			}

			// Gives the focus back once the dialog is closed or hidden, unless something else took it. While another
			// modal document is open, it belongs to the one in front, also when nothing has it, as after a dialog
			// whose document had it closes. Whether that is over, so that the menu needn't look again.
			bool giveBackLater(const Later& later)
			{
				const Rml::ElementDocument* own = GetOwnerDocument();
				const Rml::Element* focused = GetContext()->GetFocusElement();
				if (Rml::ElementDocument* modal = topmostModal(*GetContext()); modal != nullptr && modal != own)
				{
					if (focused == nullptr)
						modal->GetFocusLeafNode()->Focus();
					return false;
				}
				const Rml::Element* dialog = later.dialog.get();
				if (dialog != nullptr && dialog->GetParentNode() != nullptr && dialog->IsVisible())
				{
					// Not modal, so that something in the menu's document can take the focus while it is open.
					return focused != nullptr && focused->GetOwnerDocument() == own;
				}
				// RmlUi gives the focus of a dialog that closes to what had it last in the document behind: an item of
				// the closed menu, or the document.
				const Menu* menu = nullptr;
				for (const Rml::Element* up = focused; up != nullptr; up = up->GetParentNode())
					if (const auto* outer = dynamic_cast<const Menu*>(up))
						menu = outer;
				if (focused == nullptr || focused == own ||
					(menu != nullptr && menu->GetOwnerDocument() == own && !menu->IsClassSet("open")))
					giveBack(later.path);
				return true;
			}

			// A submenu opens right of its item, its first item level with it, or left of the item where only that
			// side fits; then it moves inside the window, as far as it must.
			void placeBeside(Rml::Element& item)
			{
				const Rml::Vector2f size = GetBox().GetSize(Rml::BoxArea::Border);
				const Rml::Vector2f origin = item.GetAbsoluteOffset(Rml::BoxArea::Border);
				Rml::Vector2f at{origin.x + item.GetBox().GetSize(Rml::BoxArea::Border).x,
					origin.y - GetBox().GetEdge(Rml::BoxArea::Padding, Rml::BoxEdge::Top) -
						GetBox().GetEdge(Rml::BoxArea::Border, Rml::BoxEdge::Top)};
				if (at.x + size.x > window().x && origin.x >= size.x)
					at.x = origin.x - size.x;
				at = inside(*this, at);
				const Rml::Vector2f now = GetAbsoluteOffset(Rml::BoxArea::Border);
				if (std::abs(now.x - at.x) >= 0.5F || std::abs(now.y - at.y) >= 0.5F)
				{
					moveTo(*this, at);
					GetContext()->RequestNextUpdate(0.0);
				}
			}

			Rml::Vector2f window() const { return Rml::Vector2f(GetContext()->GetDimensions()); }

			// The item's submenu, or null.
			static Menu* submenuOf(Rml::Element& item)
			{
				for (int i = 0; i < item.GetNumChildren(); ++i)
					if (auto* submenu = dynamic_cast<Menu*>(item.GetChild(i)))
						return submenu;
				return nullptr;
			}

			Rml::Element* focusedItem() const
			{
				Rml::Element* focused = GetContext()->GetFocusElement();
				return focused != nullptr && focused->GetParentNode() == this && focused->GetTagName() == "menuitem"
					? focused
					: nullptr;
			}

			// Right: into the focused item's submenu, unless it has nothing to focus, or else to the menu bar's next
			// menu.
			void right()
			{
				if (Rml::Element* item = focusedItem())
					if (Menu* submenu = submenuOf(*item))
					{
						submenu->SetClass("open", true);
						if (!submenu->focusFirst())
							submenu->SetClass("open", false);
						return;
					}
				switchTitle(1);
			}

			// Left: out of a submenu back to its item, or else to the menu bar's previous menu.
			void left()
			{
				if (Rml::Element* item = GetParentNode(); item != nullptr && item->GetTagName() == "menuitem")
				{
					close();
					item->Focus(true);
					return;
				}
				switchTitle(-1);
			}

			// The <menubar> title whose menu this is, or null.
			Rml::Element* title() const
			{
				Rml::ElementList bars;
				GetOwnerDocument()->GetElementsByTagName(bars, "menubar");
				for (Rml::Element* bar : bars)
					for (Rml::Element* title : titlesOf(*bar))
						if (menuOf(*title) == this)
							return title;
				return nullptr;
			}

			// The menu that this one is a submenu of, at any depth, or this one.
			Menu& outermost()
			{
				Menu* menu = this;
				for (Rml::Element* parent = GetParentNode(); parent != nullptr; parent = parent->GetParentNode())
					if (auto* outer = dynamic_cast<Menu*>(parent))
						menu = outer;
				return *menu;
			}

			// Opens the menu of the next or previous title in the menu bar that can open one, instead of the menu
			// bar's menu that this one is in.
			void switchTitle(int direction)
			{
				Menu& current = outermost();
				Rml::Element* own = current.title();
				Rml::Element* bar = closestTag(own, "menubar");
				if (bar == nullptr)
					return;
				const Rml::ElementList titles = titlesOf(*bar);
				const int count = static_cast<int>(titles.size());
				const int start = static_cast<int>(std::find(titles.begin(), titles.end(), own) - titles.begin());
				for (int step = 1; step < count; ++step)
				{
					Rml::Element* next = titles[static_cast<size_t>((start + (step * direction) + count) % count)];
					if (opens(*next))
					{
						Menu* menu = menuOf(*next);
						menu->openInstead(current, *next);
						menu->focusFirst();
						return;
					}
				}
			}

			// Adds the parent's items that are shown and not disabled, in order; with controls, also the other shown
			// controls that Tab can focus, such as a search field, at any depth outside items and submenus.
			static void addStops(Rml::Element& parent, bool controls, std::vector<Rml::Element*>& stops)
			{
				for (int i = 0; i < parent.GetNumChildren(); ++i)
				{
					Rml::Element* child = parent.GetChild(i);
					if (!child->IsVisible() || child->HasAttribute("disabled"))
						continue;
					if (child->GetTagName() == "menuitem")
					{
						stops.push_back(child);
						continue;
					}
					if (!controls || child->GetTagName() == "menu")
						continue;
					const Rml::ComputedValues& style = child->GetComputedValues();
					if (style.tab_index() == Rml::Style::TabIndex::Auto && style.focus() != Rml::Style::Focus::None)
						stops.push_back(child);
					else
						addStops(*child, controls, stops);
				}
			}

			// Focuses the next or previous item that is shown and not disabled, or with controls (for Tab) the next or
			// previous of those and the menu's other controls, as also in a menu without items, and scrolls it into
			// view in a menu that scrolls, as RmlUi's own Tab does (#1933); false if there is none. Hidden items, e.g.
			// those a search leaves out, are skipped.
			bool moveFocus(int direction, bool controls = false)
			{
				std::vector<Rml::Element*> items;
				addStops(*this, controls, items);
				if (items.empty() && !controls)
					addStops(*this, true, items); // a menu without items, such as a setup pane of toggle buttons
				if (items.empty())
					return false;
				const auto focused = std::find(items.begin(), items.end(), GetContext()->GetFocusElement());
				const int count = static_cast<int>(items.size());
				int index = direction > 0 ? 0 : count - 1;
				if (focused != items.end())
					index = (static_cast<int>(focused - items.begin()) + direction + count) % count;
				Rml::Element& item = *items[static_cast<size_t>(index)];
				item.Focus(true);
				item.ScrollIntoView({Rml::ScrollAlignment::Nearest, Rml::ScrollAlignment::Nearest,
					Rml::ScrollBehavior::Instant, Rml::ScrollParentage::Closest});
				return true;
			}

			// Takes the menu and its open submenus off the screen; the focus stays.
			void hide()
			{
				SetClass("open", false);
				SetClass("keys", false);
				m_at.reset();
				Rml::ElementList open;
				QuerySelectorAll(open, "menu.open");
				for (Rml::Element* submenu : open)
					submenu->SetClass("open", false);
			}

			// Remembers where the focus is as the place to give it back to when the menu closes, unless the
			// menu is open already, or the focus is in a menu: another menu closes first and gives it back.
			void remember()
			{
				if (IsClassSet("open") || GetContext() == nullptr)
					return;
				m_later.reset();
				Rml::Element* focus = GetContext()->GetFocusElement();
				for (const Rml::Element* up = focus; up != nullptr; up = up->GetParentNode())
					if (dynamic_cast<const Menu*>(up) != nullptr)
						return;
				m_before = focusPath(focus);
			}

			// Where open() opened the menu and, once it settled, where it is; until it closes.
			std::optional<Rml::Vector2f> m_at;
			Rml::Vector2f m_opened;                  // where open() opened it
			Rml::Vector2f m_window;                  // its window's size when it opened or moved for that last
			Rml::ObserverPtr<Rml::Element> m_button; // what it opened under
			std::string m_buttonPath;                // and what that stands for (pathOf)
			FocusPath m_before;                      // what had the focus before it opened
			std::optional<Later> m_later;            // once it closed while another document had the focus
			bool m_settling = false;                 // no input came since it opened
			bool m_resized = false;                  // since the last update
		};

		Menu* menuOf(const Rml::Element& button)
		{
			const auto id = button.GetAttribute<Rml::String>("menu", "");
			return id.empty() ? nullptr : dynamic_cast<Menu*>(button.GetOwnerDocument()->GetElementById(id));
		}

		// The text of an element that its style sheet cuts off with an ellipsis where it doesn't fit (text-overflow),
		// or a drop-down list's selected text that is; empty while all of it shows.
		std::string cutText(Rml::Element& element)
		{
			if (rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(&element) != nullptr)
			{
				for (int i = 0; i < element.GetNumChildren(true); ++i)
					if (Rml::Element* part = element.GetChild(i); part->GetTagName() == "selectvalue")
						return cutText(*part);
				return {};
			}
			if (element.GetComputedValues().text_overflow() == Rml::Style::TextOverflow::Clip ||
				element.GetScrollWidth() <= element.GetClientWidth())
				return {};
			return elementText(element);
		}

		// The element whose tooltip shows with the mouse over the element: the nearest one with a title or a cut off
		// text. A drop-down list stands for its selected text.
		Rml::Element* tippedAt(Rml::Element* element)
		{
			while (element != nullptr && !element->HasAttribute("title") &&
				(element->GetTagName() == "selectvalue" || cutText(*element).empty()))
				element = element->GetParentNode();
			return element;
		}

		// A document's tooltip: the title attribute of the element under the mouse, or of its nearest ancestor with
		// one, and a text that doesn't fit its element (#3169, #3170), with the keys of the command it runs appended
		// (#2798), shown under the mouse once the mouse has rested there; the state class .shown while it's shown.
		// After the title of a widget with a number comes its value (widgets::NumberWidget), kept up to date, and while
		// the user changes that, by mouse or keyboard, the tooltip shows wherever the mouse is.
		class Tooltip final : public Rml::Element
		{
		public:
			using Rml::Element::Element;

			// The key commands whose bindings the tooltips show.
			void setKeys(const KeyCommands* keys) { m_keys = keys; }

			// The mouse is over the element now, at a point in the window's pixels.
			void hover(Rml::Element* element, Rml::Vector2f at)
			{
				m_mouse = at;
				if (m_changing) // a drag keeps its widget's value
					return;
				Rml::Element* titled = tippedAt(element);
				if (titled == m_titled.get())
					return;
				// The element whose tooltip shows was rendered anew under the mouse with the same title: the tooltip
				// stays as it is, without hiding and showing again (#1121).
				const Rml::Element* old = m_titled.get();
				if (titled != nullptr && IsClassSet("shown") &&
					(old == nullptr || old->GetOwnerDocument() == nullptr) &&
					titled->GetAttribute<Rml::String>("title", "") == m_baseTitle)
				{
					m_titled = titled->GetObserverPtr();
					m_tracking = true;
					m_looking = false;
					return;
				}
				hide();
				if (titled == nullptr)
					return;
				m_titled = titled->GetObserverPtr();
				m_tracking = true;
				m_due = now() + g_tooltipDelay;
				GetContext()->RequestNextUpdate(g_tooltipDelay);
			}

			// The mouse moved within the element it's over, or elsewhere in the document.
			void moved(Rml::Vector2f at) { m_mouse = at; }

			// The user changes the value of a widget with a number: its value shows until released, and a moment on
			// if the mouse isn't there.
			void readOut(Rml::Element& widget)
			{
				if (readoutOf(&widget).empty() || !widget.HasAttribute("title"))
					return;
				if (m_titled.get() != &widget)
				{
					hide();
					m_titled = widget.GetObserverPtr();
					m_tracking = true;
				}
				m_changing = true;
				m_due = now();
				GetContext()->RequestNextUpdate(0.0);
			}

			void released()
			{
				if (!m_changing)
					return;
				m_changing = false;
				m_until = now() + g_readoutLinger;
				GetContext()->RequestNextUpdate(g_readoutLinger);
			}

			// The mouse was pressed or the wheel turned: the tooltip goes, unless it shows a widget's value.
			void dismiss()
			{
				if (readoutOf(m_titled.get()).empty())
					hide();
			}

			// A key was pressed: the tooltip goes, unless an arrow key that changes its widget's value is held, also
			// once the value reached its end.
			void keyPressed(Rml::Element* target, int key)
			{
				const bool arrow = key == Rml::Input::KI_UP || key == Rml::Input::KI_DOWN ||
					key == Rml::Input::KI_LEFT || key == Rml::Input::KI_RIGHT;
				// A click on a widget gives the focus to the part under the mouse.
				if (!m_changing || !arrow || !m_titled || !m_titled->Contains(target))
					hide();
			}

			void hide()
			{
				m_changing = false;
				m_until = 0.0;
				m_titled.reset();
				m_tracking = false;
				m_looking = false;
				m_shownTitle.clear();
				m_baseTitle.clear();
				SetClass("shown", false);
			}

		protected:
			void OnUpdate() override
			{
				Rml::Element::OnUpdate();
				Rml::Element* titled = m_titled.get();
				if (titled == nullptr || titled->GetOwnerDocument() == nullptr)
					m_changing = false; // its widget went in the middle of a gesture, whose end never comes
				// An element that isn't hovered any more is gone from under the mouse like a destroyed one: an element
				// taken out and kept has its :hover cleared without a Mouseout reaching the document. RmlUi sets
				// :hover in the default action of the Mouseover, which a listener that stops the event keeps from
				// running: such an element gets no tooltip, and nothing stops the event in the app.
				// A widget whose value changes, or just did, keeps its tooltip without the mouse.
				if (titled != nullptr && !m_changing && now() >= m_until && !titled->IsPseudoClassSet("hover"))
				{
					m_titled.reset();
					titled = nullptr;
				}
				if (titled == nullptr)
				{
					if (m_looking)
					{
						// The update after the one that found the element gone: the hover chain was updated at its
						// start, with the layout of the update before. The element under the mouse now is the one
						// that replaced the removed one, or a part of an ancestor: either gets its tooltip, which
						// no Mouseover starts when the ancestor was in the hover chain already.
						m_looking = false;
						lookUp();
						titled = m_titled.get();
					}
					else if (m_tracking)
					{
						// The element may have gone from under the mouse, when a list is rendered anew. The one that
						// replaces it is under the mouse only once it's laid out, which this update did: one more
						// update looks. A shown tooltip waits for that look: the element in its place may have the
						// same title, and then the tooltip stays as it is (#1121).
						m_tracking = false;
						m_looking = true;
						GetContext()->RequestNextUpdate(0.0);
						return;
					}
					if (titled == nullptr)
					{
						if (IsClassSet("shown"))
						{
							m_shownTitle.clear();
							m_baseTitle.clear();
							SetClass("shown", false);
						}
						return;
					}
				}
				if (IsClassSet("shown"))
				{
					if (m_keys != nullptr && m_keys->bindingsRevision() != m_shownRevision)
						readTitle(*titled);
					if (const Rml::String text = textOf(*titled); text != m_shownText)
					{
						m_shownText = text;
						SetInnerRML(Rml::StringUtilities::EncodeRml(m_shownText));
						GetContext()->RequestNextUpdate(0.0);
					}
					if (const double left = m_until - now(); left > 0.0 && !m_changing)
						GetContext()->RequestNextUpdate(left);
					return;
				}
				if (const double wait = m_due - now(); wait > 0.0)
				{
					GetContext()->RequestNextUpdate(wait);
					return;
				}
				m_baseTitle = titled->GetAttribute<Rml::String>("title", "");
				readTitle(*titled);
				m_shownText = textOf(*titled);
				SetInnerRML(Rml::StringUtilities::EncodeRml(m_shownText));
				SetClass("shown", true);
				// Under the mouse where it rests now, not where it entered the element, or under a widget that the
				// keyboard changes.
				const float ratio = GetContext()->GetDensityIndependentPixelRatio();
				if ((m_changing || now() < m_until) && !titled->IsPseudoClassSet("hover") &&
					!titled->IsPseudoClassSet("active"))
					m_at = titled->GetAbsoluteOffset(Rml::BoxArea::Border) +
						Rml::Vector2f(0.0F, titled->GetOffsetHeight() + (g_readoutGap * ratio));
				else
					m_at = m_mouse + Rml::Vector2f(0.0F, g_tooltipOffset * ratio);
				moveTo(*this, m_at);
				m_placed = m_at;
			}

			// Once laid out with its text, the tooltip moves inside the window if it isn't, and back to the point
			// where it belongs if it fits there: the first layout of a shown tooltip is as wide as its text could be,
			// and moves it to the window's left edge.
			void OnResize() override
			{
				Rml::Element::OnResize();
				if (IsClassSet("shown"))
					if (const Rml::Vector2f at = inside(*this, m_at); at != m_placed)
					{
						moveTo(*this, at);
						m_placed = at;
						GetContext()->RequestNextUpdate(0.0); // the layout sets its place for the next update
					}
			}

		private:
			// The value a widget with a number shows in its tooltip, or empty.
			static std::string readoutOf(const Rml::Element* element)
			{
				const auto* widget = dynamic_cast<const widgets::NumberWidget*>(element);
				return widget != nullptr ? widget->readout() : std::string();
			}

			// The title with the keys of its command.
			void readTitle(const Rml::Element& titled)
			{
				m_shownRevision = m_keys != nullptr ? m_keys->bindingsRevision() : 0;
				m_shownTitle = m_keys != nullptr ? m_keys->tooltipText(titled, m_baseTitle) : m_baseTitle;
			}

			Rml::String textOf(Rml::Element& titled) const
			{
				std::string shown = readoutOf(&titled);
				if (shown.empty())
					shown = cutText(titled);
				if (shown.empty() || m_shownTitle.find(shown) != std::string::npos)
					return m_shownTitle;
				return m_shownTitle.empty() ? shown : m_shownTitle + ": " + shown;
			}

			// What the mouse is over now, if it's in this tooltip's document, for its tooltip.
			void lookUp()
			{
				Rml::Element* hovered = GetContext()->GetHoverElement();
				if (hovered == nullptr || hovered->GetOwnerDocument() != GetOwnerDocument())
					return;
				// Not an element without :hover (one whose Mouseover a listener stopped): OnUpdate would drop it and
				// look again, update after update.
				if (const Rml::Element* titled = tippedAt(hovered);
					titled != nullptr && !titled->IsPseudoClassSet("hover"))
					return;
				hover(hovered, m_mouse);
			}

			const KeyCommands* m_keys = nullptr;
			Rml::ObserverPtr<Rml::Element> m_titled; // whose title is shown, or waits to be
			Rml::String m_baseTitle;                 // its title attribute, while the tooltip shows
			Rml::String m_shownTitle;                // that with its keys, while the tooltip shows
			Rml::String m_shownText;                 // the text shown: that with a widget's value
			uint64_t m_shownRevision = 0;            // of the key commands' bindings the shown text has
			// hover() set m_titled and hide() hasn't cleared it: if m_titled is empty, its element is gone or not
			// hovered
			bool m_tracking = false;
			bool m_looking = false; // its element is gone: the next update looks for the one under the mouse
			Rml::Vector2f m_mouse;  // where the mouse was last seen, in the window's pixels
			Rml::Vector2f m_at;     // where it belongs, under the mouse
			Rml::Vector2f m_placed; // where it was moved last: m_at, or inside the window
			double m_due = 0.0;
			bool m_changing = false; // the user changes the value of the widget it shows
			double m_until = 0.0;    // how long it shows without the mouse once that ended
		};

		// <notification>: a message that shows for a moment. Setting its attribute text, also to the text it has,
		// shows the text with the state class .shown for duration seconds (its attribute, 1.5 by default).
		class Notification final : public Rml::Element
		{
		public:
			using Rml::Element::Element;

		protected:
			void OnAttributeChange(const Rml::ElementAttributes& changed) override
			{
				Rml::Element::OnAttributeChange(changed);
				const auto text = changed.find("text");
				if (text == changed.end() || text->second.Get<Rml::String>().empty())
					return;
				SetInnerRML(Rml::StringUtilities::EncodeRml(text->second.Get<Rml::String>()));
				const auto duration = GetAttribute<double>("duration", g_notificationDuration);
				m_due = now() + duration;
				SetClass("shown", true);
				if (Rml::Context* context = GetContext())
					context->RequestNextUpdate(duration);
			}

			void OnUpdate() override
			{
				Rml::Element::OnUpdate();
				if (!IsClassSet("shown"))
					return;
				if (const double wait = m_due - now(); wait > 0.0)
					GetContext()->RequestNextUpdate(wait);
				else
					SetClass("shown", false);
			}

		private:
			double m_due = 0.0; // when it hides, on RmlUi's clock
		};

		// <dialog>: a dialog in a document of its own, which the app shows, usually modal. It opens in the middle of
		// the window, and dragging its .dialog-titlebar moves it. Escape closes it with the result "cancel", Enter
		// clicks its button.primary (also from a text field, and from a value field with autofocus, after it takes the
		// number typed) unless the focused control takes Enter, and a click on an element with a result attribute
		// closes it with that result. Closing sends a close event with the parameter "result", then closes the
		// document. In the settings window (a document with the class g_embeddedDialogClass) it stays where the style
		// sheets put it: only Escape does something, sending g_dialogLeaveEvent.
		class Dialog final : public Rml::Element
		{
		public:
			explicit Dialog(const Rml::String& tag) : Rml::Element(tag)
			{
				for (const Rml::EventId id : {Rml::EventId::Dragstart, Rml::EventId::Drag})
					AddEventListener(id, &m_listener);
			}

			~Dialog() override
			{
				for (const Rml::EventId id : {Rml::EventId::Dragstart, Rml::EventId::Drag})
					RemoveEventListener(id, &m_listener);
			}

			Dialog(const Dialog&) = delete;
			Dialog& operator=(const Dialog&) = delete;
			Dialog(Dialog&&) = delete;
			Dialog& operator=(Dialog&&) = delete;

			void ProcessDefaultAction(Rml::Event& event) override
			{
				Rml::Element::ProcessDefaultAction(event);
				if (event.GetId() != Rml::EventId::Click)
					return;
				if (const Rml::Element* button = closestWith(event.GetTargetElement(), "result");
					button != nullptr && !button->HasAttribute("disabled"))
					close(button->GetAttribute<Rml::String>("result", ""));
			}

			// Sends the close event with the result and closes the document, once: a dialog that is closing already
			// stays as it is (closeDialog).
			bool close(const std::string& result)
			{
				if (m_closed)
					return false;
				m_closed = true;
				Rml::Dictionary parameters;
				parameters["result"] = result;
				DispatchEvent(g_dialogCloseEvent, parameters);
				GetOwnerDocument()->Close();
				return true;
			}

			// A key pressed anywhere in the dialog's document, before text fields keep Enter to themselves.
			void key(Rml::Event& event)
			{
				// A multi-line text field takes Enter, and a value field being edited both keys, unless it has
				// autofocus: then it is the dialog's main field, which works like a text field.
				Rml::Element* target = event.GetTargetElement();
				const Rml::Element* field = closestTag(target, "valuefield", this);
				const bool mainField = field != nullptr && field->HasAttribute("autofocus");
				if (closestTag(target, "textarea", this) != nullptr ||
					(field != nullptr && !mainField && field->IsClassSet("editing")))
					return;
				const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
				if (embedded())
				{
					if (key != Rml::Input::KI_ESCAPE)
						return;
					event.StopPropagation();
					DispatchEvent(g_dialogLeaveEvent, Rml::Dictionary());
					return;
				}
				if (key == Rml::Input::KI_ESCAPE)
				{
					event.StopPropagation();
					close("cancel");
				}
				else if (key == Rml::Input::KI_RETURN || key == Rml::Input::KI_NUMPADENTER)
				{
					// A focused button clicks itself, a drop-down list opens or closes, a value field other than the
					// main one starts editing.
					if ((field != nullptr && !mainField) || closestTag(target, "button", this) != nullptr ||
						closestTag(target, "select", this) != nullptr)
						return;
					Rml::Element* primary = QuerySelector("button.primary");
					if (primary == nullptr || primary->HasAttribute("disabled"))
						return;
					event.StopPropagation();
					// Leaving the value field being edited takes the number typed, before OK reads it.
					if (field != nullptr && field->IsClassSet("editing"))
						target->Blur();
					primary->Click();
				}
			}

		protected:
			// The first layout puts the dialog in the middle of the window. A dialog that grows later (rows that
			// show, a message that gets longer) grows down and to the right from where it is, so a layout that
			// takes it past the window's edge moves it back inside.
			void OnResize() override
			{
				Rml::Element::OnResize();
				if (GetContext() == nullptr || embedded())
					return;
				if (fitHeight(*this))
					GetContext()->RequestNextUpdate(0.0); // laid out again, and then moved inside the window
				if (m_placed)
				{
					const Rml::Vector2f at = GetAbsoluteOffset(Rml::BoxArea::Border);
					if (const Rml::Vector2f kept = inside(*this, at); kept != at)
						moveTo(*this, kept);
					return;
				}
				m_placed = true;
				const Rml::Vector2f window(GetContext()->GetDimensions());
				moveTo(*this, ((window - GetBox().GetSize(Rml::BoxArea::Border)) * 0.5F).Round());
			}

			// A window that gets shorter or narrower under the dialog leaves the dialog's box as it is, so OnResize
			// doesn't run: here the dialog scrolls and moves inside the window, as menus do (#1933). Only when the
			// window's size changed, so that a drag can still take the dialog past the window's edge.
			void OnUpdate() override
			{
				Rml::Element::OnUpdate();
				if (embedded() && std::exchange(m_placed, false))
				{
					// The layout while the document loaded placed it.
					RemoveProperty("left");
					RemoveProperty("top");
					SetClass("scrolls", false);
				}
				if (GetContext() == nullptr || !m_placed ||
					std::exchange(m_window, GetContext()->GetDimensions()) == GetContext()->GetDimensions())
					return;
				if (fitHeight(*this))
					GetContext()->RequestNextUpdate(0.0); // laid out again, and then moved inside the window
				const Rml::Vector2f at = GetAbsoluteOffset(Rml::BoxArea::Border);
				if (const Rml::Vector2f kept = inside(*this, at); kept != at)
					moveTo(*this, kept);
			}

		private:
			bool embedded() const
			{
				const Rml::ElementDocument* document = GetOwnerDocument();
				return document != nullptr && document->IsClassSet(g_embeddedDialogClass);
			}

			void listen(Rml::Event& event)
			{
				// Drags of the widgets inside, such as a fader or a fade display, come here too: RmlUi doesn't let
				// them stop.
				if (event.GetTargetElement() == nullptr || !event.GetTargetElement()->IsClassSet("dialog-titlebar"))
					return;
				const Rml::Vector2f mouse(event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F));
				switch (event.GetId())
				{
				case Rml::EventId::Dragstart:
					m_grab = mouse - GetAbsoluteOffset(Rml::BoxArea::Border);
					break;
				case Rml::EventId::Drag:
					moveTo(*this, mouse - m_grab);
					break;
				default:
					break;
				}
			}

			Listener m_listener{[this](Rml::Event& event) { listen(event); }};
			Rml::Vector2f m_grab; // where the mouse holds the dialog
			bool m_placed = false;
			Rml::Vector2i m_window; // the window's size in the last update
			bool m_closed = false;
		};

#ifdef __APPLE__
		constexpr bool g_altOpensMenuBar = false; // the system menu bar has the keys there
#else
		constexpr bool g_altOpensMenuBar = true;
#endif

		// Alt is held alone, so releasing it toggles the menu bar. One keyboard has it for every window.
		bool g_altAlone = false;

		// What every document gets: the behaviour of attributes that any element can have (contextmenu, menu and
		// title), menus that close on a click elsewhere or on Escape, menu bars whose titles the mouse moves between
		// and that Alt opens, the keys of its dialog, and a tooltip. It listens in the capture phase, before the
		// elements do.
		class Popups final : public Rml::Plugin
		{
		public:
			explicit Popups(const KeyCommands* keys) : m_keys(keys) {}

			int GetEventClasses() override { return EVT_DOCUMENT; }

			void OnDocumentLoad(Rml::ElementDocument* document) override
			{
				Rml::Element* tooltip = document->AppendChild(document->CreateElement("tooltip"));
				if (auto* element = dynamic_cast<Tooltip*>(tooltip))
					element->setKeys(m_keys);
				m_tooltips[document] = tooltip->GetObserverPtr();
				Rml::ElementList menus;
				document->GetElementsByTagName(menus, "menu");
				for (Rml::Element* menu : menus)
					Menu::addArrows(*menu);
				for (const Rml::EventId id : g_events)
					document->AddEventListener(id, &m_listener, true);
				document->AddEventListener("gestureend", &m_listener, true);
			}

			void OnDocumentUnload(Rml::ElementDocument* document) override
			{
				m_tooltips.erase(document);
				m_pressed = {}; // no observer may outlive RmlUi
			}

		private:
			static constexpr std::array<Rml::EventId, 11> g_events = {Rml::EventId::Change, Rml::EventId::Mousedown,
				Rml::EventId::Mouseup, Rml::EventId::Click, Rml::EventId::Keydown, Rml::EventId::Keyup,
				Rml::EventId::Mouseover, Rml::EventId::Mousescroll, Rml::EventId::Mouseout, Rml::EventId::Mousemove,
				Rml::EventId::Focus};

			// The button with a menu that a press gave the focus, and where the focus was before.
			struct Pressed
			{
				Rml::ObserverPtr<Rml::Element> button;
				FocusPath from;
			};

			// The focus goes to an element, before the context has it as its focus: a press on a button with a menu
			// takes it from what the menu gives it back to (#3048). The button gets the event also when the press
			// focuses an element in it, such as its icon. A focus that keys gave is visible: then the button is what
			// had the focus before its menu opens.
			void focusing(const Rml::Event& event)
			{
				Rml::Element* button = event.GetTargetElement();
				if (button == nullptr || !button->HasAttribute("menu"))
					return;
				Pressed pressed;
				Rml::Context* context = button->GetContext();
				if (context != nullptr && !event.GetParameter("focus_visible", false))
				{
					Rml::Element* focused = context->GetFocusElement();
					const Rml::Element* other = closestWith(focused, "menu");
					const Menu* menu = nullptr;
					for (const Rml::Element* up = focused; up != nullptr; up = up->GetParentNode())
						if (const auto* outer = dynamic_cast<const Menu*>(up))
							menu = outer;
					if (menu != nullptr)
						pressed.from = menu->before(); // still open: the press closes it after this
					else if (other != nullptr && other == m_pressed.button.get())
						pressed.from = m_pressed.from; // from a button pressed before, whose menu didn't open
					else
						pressed.from = focusPath(focused);
					pressed.button = button->GetObserverPtr();
				}
				m_pressed = std::move(pressed);
			}

			void handle(Rml::Event& event)
			{
				if (event == Rml::EventId::Focus)
				{
					focusing(event);
					return;
				}
				Rml::ElementDocument* document = event.GetCurrentElement()->GetOwnerDocument();
				const Rml::Vector2f mouse(event.GetParameter("mouse_x", 0.0F), event.GetParameter("mouse_y", 0.0F));
				Tooltip* tooltip = tooltipOf(*document);
				if (event == Rml::EventId::Mousemove)
				{
					// RmlUi sends no Mouseover for a move within an element: where the mouse rests, for the tooltip
					// that comes after the element under it is gone. Every move gets here, also during a drag.
					if (tooltip != nullptr)
						tooltip->moved(mouse);
					// The mouse took a menu over from the keys: over an item, as when it entered it (#568).
					if (const Rml::Element* item = closestTag(event.GetTargetElement(), "menuitem"))
					{
						if (auto* menu = dynamic_cast<Menu*>(item->GetParentNode()))
							menu->hover(*item);
					}
					else if (auto* menu = dynamic_cast<Menu*>(closestTag(event.GetTargetElement(), "menu")))
					{
						menu->moved();
					}
					return;
				}
				Rml::Element* target = event.GetTargetElement();
				if (event == Rml::EventId::Change || event == "gestureend")
				{
					// A gesture of a widget with a number.
					if (tooltip != nullptr && event == "gestureend")
						tooltip->released();
					else if (tooltip != nullptr && event.GetParameters().count("gesture") != 0)
						tooltip->readOut(*target);
					return;
				}
				const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
				if (event == Rml::EventId::Mousedown || event == Rml::EventId::Mouseup ||
					event == Rml::EventId::Keydown)
					for (Menu* menu : openMenus(*document))
						menu->settle(); // input after the menu opened, e.g. a press's release or a key for its search
				switch (event.GetId())
				{
				case Rml::EventId::Mouseover:
					// What the mouse is over now: the elements it entered get the event innermost first.
					if (tooltip != nullptr)
						tooltip->hover(document->GetContext()->GetHoverElement(), mouse);
					hoverTitle(target);
					if (const Rml::Element* item = closestTag(target, "menuitem"))
						if (auto* menu = dynamic_cast<Menu*>(item->GetParentNode()))
							menu->hover(*item);
					break;
				case Rml::EventId::Mouseout:
					// The mouse left the document, or an element within it: the tooltip goes, and the one of the
					// element it is over now comes. A part of an ancestor in the hover chain already gets no
					// Mouseover, so the context's hover element is the one to look at, if it's in this document.
					if (tooltip != nullptr)
					{
						Rml::Element* hovered = document->GetContext()->GetHoverElement();
						if (target == document || hovered == nullptr || hovered->GetOwnerDocument() != document)
							tooltip->hide();
						else
							tooltip->hover(hovered, mouse);
					}
					break;
				case Rml::EventId::Mousescroll:
					if (tooltip != nullptr)
						tooltip->dismiss();
					g_altAlone = false; // Alt with the mouse isn't Alt alone
					break;
				case Rml::EventId::Mouseup:
					g_altAlone = false;
					break;
				case Rml::EventId::Mousedown:
				{
					if (tooltip != nullptr && event.GetParameter("button", 0) == 0)
						tooltip->dismiss();
					else if (tooltip != nullptr)
						tooltip->hide();
					g_altAlone = false;
					// A click outside the open menus closes them, except on the button of a menu, which toggles it.
					const Rml::Element* button = closestWith(target, "menu");
					for (Menu* menu : openMenus(*document))
						if (!contains(*menu, target) && (button == nullptr || menuOf(*button) != menu))
							menu->close();
					// A right click opens the context menu; with a modifier key, the one in modifiercontextmenu if
					// there is one.
					if (event.GetParameter("button", 0) == 1)
						if (const Rml::Element* owner = closestWith(target, "contextmenu"))
						{
							const char* attribute = owner->HasAttribute("modifiercontextmenu") && modified(event)
								? "modifiercontextmenu"
								: "contextmenu";
							if (Menu* menu = byId(*document, owner->GetAttribute<Rml::String>(attribute, "")))
								menu->open(mouse);
						}
					break;
				}
				case Rml::EventId::Click:
					if (Rml::Element* button = closestWith(target, "menu");
						button != nullptr && !button->HasAttribute("disabled"))
						if (Menu* menu = menuOf(*button))
						{
							// A click toggles the menu under its button. A text field being edited (.editing) keeps
							// its clicks: it doesn't open the menu (#1688).
							if (!menu->openedUnder(*button) && !button->IsClassSet("editing"))
								menu->openUnder(*button,
									m_pressed.button.get() == button &&
											contains(*button, document->GetContext()->GetFocusElement())
										? &m_pressed.from
										: nullptr);
							else if (menu->IsClassSet("open"))
								menu->closeFrom(*button);
						}
					break;
				case Rml::EventId::Keydown:
					if (tooltip != nullptr)
						tooltip->keyPressed(target, key);
					// Alt alone arms the menu bar, for when it's released; any other key with it disarms it.
					g_altAlone = isAlt(key) && !otherModifiers(event);
					// Escape closes the open menus or drop-down list, not the dialog around them.
					if (key == Rml::Input::KI_ESCAPE)
					{
						if (const std::vector<Menu*> open = openMenus(*document); !open.empty())
						{
							// A submenu that keys opened closes first, the innermost one, as Left does; without one,
							// every open menu closes.
							Menu* inner = nullptr;
							int depth = 0;
							for (Menu* menu : open)
							{
								int level = 0;
								if (Menu* submenu = menu->innermostOpen(level); level > depth)
								{
									inner = submenu;
									depth = level;
								}
							}
							if (inner != nullptr)
								inner->close();
							else
								for (Menu* menu : open)
									menu->close();
							event.StopPropagation(); // Escape closed the menu, not the dialog around it
							break;
						}
						if (auto* select = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(target);
							select != nullptr && select->IsSelectBoxVisible())
						{
							select->CancelSelectBox(); // and the list keeps the option it had
							event.StopPropagation();
							break;
						}
					}
					if (Dialog* dialog = dialogOf(*document))
						dialog->key(event);
					break;
				case Rml::EventId::Keyup:
					if (g_altAlone && isAlt(key) && !otherModifiers(event))
						toggleMenuBar(*document);
					g_altAlone = false;
					break;
				default:
					break;
				}
			}

			static bool isAlt(int key)
			{
				return g_altOpensMenuBar && (key == Rml::Input::KI_LMENU || key == Rml::Input::KI_RMENU);
			}

			static bool modified(const Rml::Event& event)
			{
				return otherModifiers(event) || event.GetParameter<int>("alt_key", 0) != 0;
			}

			static bool otherModifiers(const Rml::Event& event)
			{
				return event.GetParameter<int>("ctrl_key", 0) != 0 || event.GetParameter<int>("shift_key", 0) != 0 ||
					event.GetParameter<int>("meta_key", 0) != 0;
			}

			// With the menu of a menu bar's title open, the mouse over another of its titles opens that title's menu
			// instead.
			static void hoverTitle(Rml::Element* target)
			{
				Rml::Element* title = closestWith(target, "menu");
				Rml::Element* bar = closestTag(title, "menubar");
				if (bar == nullptr || !opens(*title) || menuOf(*title)->IsClassSet("open"))
					return;
				for (const Rml::Element* other : titlesOf(*bar))
					if (Menu* open = menuOf(*other); open != nullptr && open->IsClassSet("open"))
					{
						menuOf(*title)->openInstead(*open, *title);
						return;
					}
			}

			// Alt alone: closes the open menu of the window's menu bar, or else closes the other menus and opens the
			// menu of its first title that opens one, with the first item focused. The window's menu bar is the first
			// one shown in its documents. A modal document, such as a dialog, keeps the key, as from key commands.
			static void toggleMenuBar(Rml::ElementDocument& focused)
			{
				if (focused.IsModal())
					return;
				Rml::Context* context = focused.GetContext();
				for (int i = 0; i < context->GetNumDocuments(); ++i)
				{
					Rml::ElementList bars;
					context->GetDocument(i)->GetElementsByTagName(bars, "menubar");
					for (Rml::Element* bar : bars)
					{
						if (!bar->IsVisible(true))
							continue;
						const Rml::ElementList titles = titlesOf(*bar);
						bool closed = false;
						for (const Rml::Element* title : titles)
							if (Menu* menu = menuOf(*title); menu != nullptr && menu->IsClassSet("open"))
							{
								menu->close();
								closed = true;
							}
						const auto first = std::find_if(
							titles.begin(), titles.end(), [](const Rml::Element* title) { return opens(*title); });
						if (!closed && first != titles.end())
						{
							for (Menu* open : openMenus(*bar->GetOwnerDocument())) // a context menu, say
								open->close();
							Menu* menu = menuOf(**first);
							menu->openUnder(**first);
							menu->focusFirst();
						}
						return;
					}
				}
			}

			// The document's tooltip, made when it loaded: found without a walk of the document, which every mouse move
			// would pay for.
			Tooltip* tooltipOf(Rml::ElementDocument& document) const
			{
				const auto found = m_tooltips.find(&document);
				return found == m_tooltips.end() ? nullptr : dynamic_cast<Tooltip*>(found->second.get());
			}

			static Dialog* dialogOf(Rml::ElementDocument& document)
			{
				Rml::ElementList found;
				document.GetElementsByTagName(found, "dialog");
				return found.empty() ? nullptr : dynamic_cast<Dialog*>(found.front());
			}

			static Menu* byId(Rml::ElementDocument& document, const std::string& id)
			{
				return id.empty() ? nullptr : dynamic_cast<Menu*>(document.GetElementById(id));
			}

			static std::vector<Menu*> openMenus(Rml::ElementDocument& document)
			{
				Rml::ElementList found;
				document.QuerySelectorAll(found, "menu.open");
				std::vector<Menu*> menus;
				for (Rml::Element* element : found)
					if (auto* menu = dynamic_cast<Menu*>(element))
						menus.push_back(menu);
				return menus;
			}

			Listener m_listener{[this](Rml::Event& event) { handle(event); }};
			std::unordered_map<const Rml::ElementDocument*, Rml::ObserverPtr<Rml::Element>> m_tooltips;
			const KeyCommands* m_keys;
			Pressed m_pressed; // the last one; no menu uses it once the focus left the button
		};
	}

	void cancelMenuBarAlt()
	{
		g_altAlone = false;
	}

	bool openMenu(Rml::Element& menu, Rml::Vector2f at)
	{
		auto* opened = dynamic_cast<Menu*>(&menu);
		if (opened != nullptr)
			opened->open(at);
		return opened != nullptr;
	}

	void fillSearchMenu(Rml::Element& menu, const std::string& rml)
	{
		Rml::Element* search = menu.GetFirstChild();
		if (search == nullptr || search->GetTagName() != "input" || !menu.IsClassSet("open"))
		{
			menu.SetInnerRML(rml);
			return;
		}
		const Rml::ElementPtr holder = menu.GetOwnerDocument()->CreateElement("div");
		holder->SetInnerRML(rml);
		holder->RemoveChild(holder->GetFirstChild()); // the RML's own search field
		while (menu.GetNumChildren() > 1)
			menu.RemoveChild(menu.GetLastChild());
		while (holder->GetNumChildren() > 0)
			menu.AppendChild(holder->RemoveChild(holder->GetFirstChild()));
		search->DispatchEvent(Rml::EventId::Change, {});
	}

	bool closeDialog(Rml::ElementDocument& document, const std::string& result)
	{
		auto* dialog = dynamic_cast<Dialog*>(document.QuerySelector("dialog"));
		return dialog != nullptr && dialog->close(result);
	}

	void registerPopupWidgets(RmlUi& rmlui, const KeyCommands* keys)
	{
		Rml::RegisterEventType(g_dialogCloseEvent, false, true, Rml::DefaultActionPhase::None);
		rmlui.registerElement<Menu>("menu");
		rmlui.registerElement<Tooltip>("tooltip");
		rmlui.registerElement<Notification>("notification");
		rmlui.registerElement<Dialog>("dialog");
		rmlui.registerPlugin(std::make_unique<Popups>(keys));
	}
}
