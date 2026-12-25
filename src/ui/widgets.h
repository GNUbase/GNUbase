// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <RmlUi/Core/Types.h>

#include <string>

namespace Rml
{
	class Element;
	class ElementDocument;
}

namespace gnubase::ui
{
	class KeyCommands;
	class RmlUi;
	class StringTable;

	// The event a <dialog> sends when it closes, with the parameter "result": "cancel" for Escape, or the result
	// attribute of what closed it.
	inline constexpr const char* g_dialogCloseEvent = "close";

	// The class of a <dialog>'s document that is a category of the settings window (docs/features/settings-window.md):
	// the dialog fills the room there and stays, and Escape in it sends the event g_dialogLeaveEvent.
	inline constexpr const char* g_embeddedDialogClass = "embedded-dialog";
	inline constexpr const char* g_dialogLeaveEvent = "dialogleave";

	// Closes the document's <dialog> with the result, as its buttons and Escape do: the close event with the result,
	// then the document closes. Returns false, and does nothing, if the document has no <dialog> or it is closing
	// already, so that a dialog never closes twice, e.g. when the app cancels it while the user's Escape closes it.
	bool closeDialog(Rml::ElementDocument& document, const std::string& result);

	// Opens the <menu> at a point in its window's pixels, as a right click opens a context menu there, e.g. for a menu
	// that a click with a modifier key opens. Returns false, and does nothing, if the element isn't a <menu>.
	bool openMenu(Rml::Element& menu, Rml::Vector2f at);

	// Fills a <menu> whose first child is a search field with the RML, which starts with that field. While the menu is
	// open it keeps the field it has, with its focus and text, and sends the field's change event, so that the menu's
	// owner filters the new items too: what comes in while the user types must not take the search away.
	void fillSearchMenu(Rml::Element& menu, const std::string& rml);

	// Alt pressed and released alone opens the menu bar. This makes the Alt held now not count as pressed alone, as a
	// key or a click with it does: the window system calls it when the Alt is not the user's, such as AltGr or one that
	// a window manager's shortcut used (a window moved by Alt and a drag).
	void cancelMenuBarAlt();

	// Whether the element is the ancestor or inside it.
	bool inside(const Rml::Element* element, const Rml::Element* ancestor);

	// The text that names a button or a menu item: its own, with one space for any white space, without the keys that a
	// menu item shows (ui/mainmenu.h) and its submenu.
	std::string labelOf(const Rml::Element& element);

	// The event a <menu> sends when it opens, before it moves inside its window, with the parameter "bottom": how tall
	// its window must be, in pixels, to show it whole where it opens. The window can grow then, as a floating strip's
	// does (docs/features/docking.md, #2443).
	inline constexpr const char* g_menuOpenEvent = "menuopen";

	// The event a <listview> sends when the user expands or collapses a tree row, with the parameters "value" (the
	// row's value) and "expanded".
	inline constexpr const char* g_treeToggleEvent = "toggle";

	// GNUbase's widget library (#54): the elements documents get for its widget tags, and the behaviour of RmlUi's own
	// ones that GNUbase adds. docs/features/widgets.md describes each widget. Widgets keep their state in attributes
	// (value, checked, disabled) and in the state classes that the themes style, and report what the user changed
	// with a "change" event whose "value" parameter is the new value, so data-value and data-checked bind them to data
	// models. Call it before loading documents that use them. Tooltips append the keys of the command of a control to
	// its title when keys is given (KeyCommands::tooltipText).
	void registerWidgets(RmlUi& rmlui, const StringTable& strings, const KeyCommands* keys = nullptr);

	// The groups of widgets that registerWidgets registers, each in a source file of its own.
	void registerValueWidgets(RmlUi& rmlui); // knobs, faders, sliders, value fields, meters
	// Menus, context menus, tooltips and dialogs, whose tooltips show the keys of the commands when keys is given.
	void registerPopupWidgets(RmlUi& rmlui, const KeyCommands* keys = nullptr);
	void registerViewWidgets(RmlUi& rmlui);                              // list, tree and table views, splitters
	void registerColorWidgets(RmlUi& rmlui, const StringTable& strings); // the color picker
	void registerFadeWidgets(RmlUi& rmlui);                              // the fade displays
}
