// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/macmenubar.h"

#include "platform/log.h"

#include <SDL3/SDL_keyboard.h>

#import <Cocoa/Cocoa.h>

#include <functional>
#include <map>
#include <string>

namespace
{
	using gnubase::ui::KeyPress;
	using gnubase::ui::SystemMenuBar;
	using gnubase::ui::SystemMenuItem;

	NSString* text(const std::string& utf8)
	{
		NSString* string = [NSString stringWithUTF8String:utf8.c_str()];
		return string != nil ? string : @"";
	}

	// The key as NSMenuItem has it; empty for one it can't show.
	NSString* keyEquivalent(Rml::Input::KeyIdentifier key)
	{
		using namespace Rml::Input;
		if (key >= KI_A && key <= KI_Z)
			return [NSString stringWithFormat:@"%c", 'a' + (key - KI_A)];
		if (key >= KI_0 && key <= KI_9)
			return [NSString stringWithFormat:@"%c", '0' + (key - KI_0)];
		if (key >= KI_NUMPAD0 && key <= KI_NUMPAD9)
			return [NSString stringWithFormat:@"%c", '0' + (key - KI_NUMPAD0)];
		if (key >= KI_F1 && key <= KI_F24)
			return [NSString stringWithFormat:@"%C", static_cast<unichar>(NSF1FunctionKey + (key - KI_F1))];
		static const std::map<KeyIdentifier, unichar> others = {{KI_RETURN, NSCarriageReturnCharacter},
			{KI_ESCAPE, 0x1B}, {KI_TAB, NSTabCharacter}, {KI_BACK, NSBackspaceCharacter}, {KI_DELETE, NSDeleteFunctionKey},
			{KI_INSERT, NSInsertFunctionKey}, {KI_HOME, NSHomeFunctionKey}, {KI_END, NSEndFunctionKey},
			{KI_PRIOR, NSPageUpFunctionKey}, {KI_NEXT, NSPageDownFunctionKey}, {KI_UP, NSUpArrowFunctionKey},
			{KI_DOWN, NSDownArrowFunctionKey}, {KI_LEFT, NSLeftArrowFunctionKey}, {KI_RIGHT, NSRightArrowFunctionKey},
			{KI_SPACE, ' '}, {KI_OEM_PERIOD, '.'}, {KI_OEM_COMMA, ','}, {KI_OEM_MINUS, '-'}, {KI_OEM_PLUS, '+'},
			{KI_NUMPADENTER, NSEnterCharacter}, {KI_MULTIPLY, '*'}, {KI_DIVIDE, '/'}, {KI_ADD, '+'}, {KI_SUBTRACT, '-'},
			{KI_DECIMAL, '.'}};
		const auto found = others.find(key);
		return found == others.end() ? @"" : [NSString stringWithFormat:@"%C", found->second];
	}

	NSEventModifierFlags modifierMask(const KeyPress& key)
	{
		using namespace Rml::Input;
		NSEventModifierFlags mask = 0;
		if ((key.modifiers & KM_META) != 0)
			mask |= NSEventModifierFlagCommand;
		if ((key.modifiers & KM_CTRL) != 0)
			mask |= NSEventModifierFlagControl;
		if ((key.modifiers & KM_ALT) != 0)
			mask |= NSEventModifierFlagOption;
		if ((key.modifiers & KM_SHIFT) != 0)
			mask |= NSEventModifierFlagShift;
		if ((key.key >= KI_NUMPAD0 && key.key <= KI_NUMPAD9) || key.key == KI_NUMPADENTER || key.key == KI_MULTIPLY ||
			key.key == KI_DIVIDE || key.key == KI_ADD || key.key == KI_SUBTRACT || key.key == KI_DECIMAL)
			mask |= NSEventModifierFlagNumericPad;
		return mask;
	}
}

// What an NSMenuItem of GNUbase's does (its representedObject).
@interface GnubaseMenuChoice : NSObject
{
@public
	std::function<void()> choose;
	BOOL enabled;
}
@end

@implementation GnubaseMenuChoice
@end

// Fills the menus as they open, and gets their items' choices.
@interface GnubaseMenus : NSObject <NSMenuDelegate>
{
@public
	SystemMenuBar bar;
	BOOL windowHasKey; // the key equivalent being looked up is one of SDL's windows'
}
@property(strong) NSMenuItem* preferences; // the application menu's
@property(strong) NSMenuItem* quit;
@property(strong) NSMenu* close; // has Close with Cmd+W, for windows that aren't SDL's; not shown
@end

@implementation GnubaseMenus

- (void)choose:(NSMenuItem*)sender
{
	GnubaseMenuChoice* choice = sender.representedObject;
	if (!windowHasKey && choice != nil && choice->choose)
		choice->choose();
}

// The application menu, SDL's, asks whether its items are enabled; the others have their items' enabled set.
- (BOOL)validateMenuItem:(NSMenuItem*)item
{
	GnubaseMenuChoice* choice = item.representedObject;
	return choice != nil && choice->enabled;
}

- (void)show:(const SystemMenuItem&)item in:(NSMenuItem*)shown
{
	shown.enabled = item.enabled;
	shown.state = item.checked ? NSControlStateValueOn : NSControlStateValueOff;
	shown.keyEquivalent = item.key ? keyEquivalent(item.key->key) : @"";
	shown.keyEquivalentModifierMask = item.key ? modifierMask(*item.key) : 0;
	if (@available(macOS 12.0, *))
		shown.allowsAutomaticKeyEquivalentLocalization = NO; // key commands follow the layout already
	GnubaseMenuChoice* choice = [[GnubaseMenuChoice alloc] init];
	choice->choose = item.choose;
	choice->enabled = item.enabled;
	shown.representedObject = choice;
	shown.target = self;
	shown.action = @selector(choose:);
}

- (void)fill:(NSMenu*)menu with:(const std::vector<SystemMenuItem>&)items
{
	menu.autoenablesItems = NO;
	[menu removeAllItems];
	for (const SystemMenuItem& item : items)
	{
		if (item.text.empty())
		{
			[menu addItem:[NSMenuItem separatorItem]];
			continue;
		}
		NSMenuItem* shown = [menu addItemWithTitle:text(item.text) action:nil keyEquivalent:@""];
		[self show:item in:shown];
		if (item.items.empty())
			continue;
		NSMenu* submenu = [[NSMenu alloc] initWithTitle:shown.title];
		[self fill:submenu with:item.items];
		shown.submenu = submenu; // which replaces its action
	}
}

- (void)menuNeedsUpdate:(NSMenu*)menu
{
	const NSInteger index = [NSApp.mainMenu indexOfItemWithSubmenu:menu];
	if (index < 0 || static_cast<size_t>(index) >= bar.menus.size())
		return;
	const std::vector<SystemMenuItem> items = bar.items(bar.menus[static_cast<size_t>(index)].id);
	if (index != 0)
	{
		[self fill:menu with:items];
		return;
	}
	// The application menu keeps SDL's items and their titles, which name the application.
	if (items.size() == 2 && self.preferences != nil && self.quit != nil)
	{
		[self show:items[0] in:self.preferences];
		[self show:items[1] in:self.quit];
	}
}

@end

@interface GnubaseMenuBar : NSMenu
@end

@implementation GnubaseMenuBar

- (BOOL)performKeyEquivalent:(NSEvent*)event
{
	NSMenu* application = self.numberOfItems > 0 ? [self itemAtIndex:0].submenu : nil;
	GnubaseMenus* menus = static_cast<GnubaseMenus*>(application.delegate);
	if (menus == nil)
		return NO;
	NSWindow* window = NSApp.keyWindow;
	if (window == nil)
	{
		// AppKit looks the key up in the menus as they are.
		for (NSMenuItem* title in self.itemArray)
			[menus menuNeedsUpdate:title.submenu];
		return [super performKeyEquivalent:event];
	}
	if (SDL_GetKeyboardFocus() != nullptr)
	{
		// SDL sends the key to its window, which runs its key command. Hide and Hide Others are the OS's, though.
		menus->windowHasKey = YES;
		const BOOL used = [application performKeyEquivalent:event];
		menus->windowHasKey = NO;
		return used;
	}
	// SDL sends no key to a window of the OS's (the About panel, a file dialog), so these run here.
	[menus menuNeedsUpdate:application];
	if ([application performKeyEquivalent:event])
		return YES;
	[menus.close itemAtIndex:0].target = window;
	return [menus.close performKeyEquivalent:event];
}

@end

namespace gnubase::ui
{
	std::shared_ptr<void> showMacMenuBar(const SystemMenuBar& menuBar)
	{
		@autoreleasepool
		{
			GnubaseMenus* menus = [[GnubaseMenus alloc] init];
			menus->bar = menuBar;
			menus.close = [[NSMenu alloc] initWithTitle:@""];
			[menus.close addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
			NSMenu* before = NSApp.mainMenu;
			NSMenu* servicesBefore = NSApp.servicesMenu;
			NSMenu* shown = [[GnubaseMenuBar alloc] initWithTitle:@""];
			for (size_t i = 0; i < menuBar.menus.size(); ++i)
			{
				NSMenuItem* title = nil;
				if (i == 0 && before.numberOfItems > 0)
					title = [[before itemAtIndex:0] copy]; // with its submenu
				if (title == nil)
					title = [[NSMenuItem alloc] initWithTitle:text(menuBar.menus[i].title) action:nil keyEquivalent:@""];
				if (title.submenu == nil)
					title.submenu = [[NSMenu alloc] initWithTitle:title.title];
				title.submenu.delegate = menus;
				[shown addItem:title];
				if (i != 0)
					continue;
				for (NSMenuItem* item in title.submenu.itemArray)
				{
					if (item.action == @selector(terminate:))
						menus.quit = item;
					else if (item.action == nil && [item.keyEquivalent isEqualToString:@","])
						menus.preferences = item;
					else if (item.submenu != nil)
						NSApp.servicesMenu = item.submenu;
				}
				if (menus.quit == nil || menus.preferences == nil)
					logging::warning("The application menu has no items for Preferences and Quit");
			}
			NSApp.mainMenu = shown;
			[menus menuNeedsUpdate:[shown itemAtIndex:0].submenu]; // Quit is GNUbase's from the start, not SDL's
			// The delegates are weak references: the menus object lives as long as what this returns.
			return std::shared_ptr<void>(nullptr,
				[menus, before, servicesBefore, shown](void* /*unused*/)
				{
					if (NSApp.mainMenu == shown)
					{
						NSApp.mainMenu = before;
						NSApp.servicesMenu = servicesBefore;
					}
					for (NSMenuItem* title in shown.itemArray)
						title.submenu.delegate = nil;
					menus->bar = {};
				});
		}
	}
}
