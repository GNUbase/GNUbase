// SPDX-License-Identifier: GPL-3.0-or-later
// The rule editor, the input transformers and the project rule editor take their text from the string table (#52,
// docs/features/localization.md): in pseudo mode their titles, labels, drop-down lists and messages show no
// untranslated text, while preset names and engine errors stay as supplied. Driven with ui::Automation as MCP's UI
// tools drive them.
#include "engine/time/tempomap.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/eventdisplay.h"
#include "ui/pseudolocale.h"
#include "uiapp.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;
namespace fs = std::filesystem;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;

	// The pseudo-localized form of a message with arguments: the table transforms each template before substituting
	// its arguments, so a message built from another translated message nests them.
	std::string pseudo(const std::string& text, std::initializer_list<std::pair<std::string, std::string>> arguments)
	{
		std::string result = ui::pseudoLocalize(text);
		for (const auto& [name, value] : arguments)
		{
			const std::string placeholder = "{" + name + "}";
			for (size_t at = result.find(placeholder); at != std::string::npos;
				at = result.find(placeholder, at + value.size()))
				result.replace(at, placeholder.size(), value);
		}
		return result;
	}

	// A MIDI track with a one-bar part and the notes C3, E3 and G3, in the project window.
	struct Fixture
	{
		Fixture() : display(app.appUi().showProject())
		{
			track = app.call("track.add", {{"type", "midi"}}).at("track").at("id").get<uint64_t>();
			part = app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * g_quarter}})
					   .at("part")
					   .at("id")
					   .get<uint64_t>();
			Json items = Json::array();
			for (const int pitch : {60, 64, 67})
				items.push_back({{"position", (pitch - 60) * g_quarter / 4}, {"length", g_quarter / 2},
					{"pitch", pitch}, {"velocity", 0.5}});
			app.call("note.add", {{"part", part}, {"notes", items}});
			REQUIRE(app.waitUntil([this] { return !display.project().value("midiParts", Json::array()).empty(); }));
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		bool shown(const std::string& selector)
		{
			const Json found = elements(selector);
			return !found.empty() && found[0].at("visible").get<bool>();
		}

		std::string text(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.empty() ? std::string() : found[0].value("text", std::string());
		}

		void click(const std::string& selector)
		{
			INFO(selector);
			REQUIRE(app.waitUntil([&] { return shown(selector); }));
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void write(const std::string& selector, const std::string& value)
		{
			click(selector);
			app.ui().key(std::nullopt, "Ctrl+A");
			app.ui().text(std::nullopt, value);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void choose(const std::string& select, int down)
		{
			click(select);
			for (int i = 0; i < std::abs(down); ++i)
				app.ui().key(std::nullopt, down > 0 ? "Down" : "Up");
			click(select);
		}

		void open(const std::string& menu, const std::string& command)
		{
			click("#menu-bar button[menu=" + menu + "]");
			click("menuitem[command=\"" + command + "\"]");
			REQUIRE(app.waitUntil([this] { return shown("#rule-editor"); }));
			app.shell().step(std::chrono::milliseconds(0)); // its Lua fills it when it shows
		}

		void cancel()
		{
			click("#rule-editor-cancel");
			REQUIRE(app.waitUntil([this] { return elements("#rule-editor").empty(); }));
		}

		std::string documentTitle()
		{
			const Json windows = app.ui().windows();
			for (const Json& window : windows.at("windows"))
				for (const Json& document : window.at("documents"))
					if (fs::u8path(document.at("source").get<std::string>()).filename().u8string() == "rule-editor.rml")
						return document.value("title", std::string());
			return {};
		}

		void audit(const std::string& selector)
		{
			const Json found = app.ui().dom(std::nullopt, selector, 32).at("elements");
			REQUIRE(found.size() == 1);
			INFO(found.dump());
			CHECK(test::translatedTree(found[0]));
		}

		int presetIndex(const std::string& name, const char* command)
		{
			const Json presets = app.call(command).at("presets");
			for (size_t i = 0; i < presets.size(); ++i)
				if (presets[i].at("name") == name)
					return static_cast<int>(i) + 1;
			return 0;
		}

		test::UiApp app{{1024, 720}, true};
		ui::EventDisplay& display;
		uint64_t track = 0;
		uint64_t part = 0;
	};
}

TEST_CASE("the rule editor and the input transformers have no untranslated text in pseudo mode", "[ui]")
{
	Fixture f;
	const std::string title = ui::pseudoLocalize("Rule Editor");
	f.display.select({f.part});

	// A MIDI rule editor: its labels, drop-down lists and a counted message.
	f.open("midi-menu", "midi.ruleEditor");
	CHECK(f.text("#rule-editor-title") == title);
	CHECK(f.documentTitle() == title);
	f.audit("#rule-editor");
	f.click("#rule-editor-insert-filter");
	f.click("#rule-editor-insert-action");
	f.audit("#rule-editor");
	f.choose("#rule-editor-action-1-operation", 11); // transpose to scale, which shows the scales
	f.audit("#rule-editor");
	f.choose("#rule-editor-preset", f.presetIndex("Select/Notes above C3", "midiRules.presets"));
	f.click("#rule-editor-apply");
	const std::string eventsFound = pseudo("{count} events found", {{"count", "2"}});
	CHECK(f.app.waitUntil([&] { return f.text("#rule-editor-message") == eventsFound; }));
	f.audit("#rule-editor-message");
	f.click("#rule-editor-insert-action");
	f.write("#rule-editor-action-1-p1", "lots");
	f.click("#rule-editor-apply");
	const std::string line = pseudo("Action line {index}", {{"index", "1"}});
	const std::string parameter = pseudo("{name}: Parameter 1", {{"name", line}});
	const std::string numberError = pseudo("{name} must be a number", {{"name", parameter}});
	CHECK(f.app.waitUntil([&] { return f.text("#rule-editor-message") == numberError; }));
	f.audit("#rule-editor-message");
	f.cancel();

	// The project input transformer: its title and an engine error, which stays as supplied.
	f.open("project-menu", "project.inputTransformer");
	CHECK(f.text("#rule-editor-title") == ui::pseudoLocalize("Project Input Transformer"));
	CHECK(f.documentTitle() == title);
	f.audit("#rule-editor");
	f.click("#rule-editor-edit");
	f.audit("#rule-editor");
	f.click("#rule-editor-insert-filter");
	f.choose("#rule-editor-filter-1-open", 1);
	f.click("#rule-editor-apply");
	CHECK(f.app.waitUntil(
		[&]
		{
			const std::string message = f.text("#rule-editor-message");
			return !message.empty() && !test::translated(message);
		}));
	f.audit("#rule-editor-message");
	f.cancel();

	// A track's input transformer, from the inspector.
	f.app.setDpRatio(1.0F);
	f.app.appUi().docking().open("inspector");
	f.app.appUi().trackList()->select({f.track});
	f.app.shell().step(std::chrono::milliseconds(0));
	const std::string select = ".inspector select[control=inputTransformer]";
	REQUIRE(f.app.waitUntil([&] { return f.shown(select); }));
	f.choose(select, 2); // Track
	REQUIRE(f.app.waitUntil([&] { return f.shown(select); }));
	f.choose(select, 1); // Open Panel...
	REQUIRE(f.app.waitUntil([&] { return f.shown("#rule-editor"); }));
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(f.text("#rule-editor-title") == ui::pseudoLocalize("Track Input Transformer"));
	CHECK(f.documentTitle() == title);
	f.audit("#rule-editor");
	f.click("#rule-editor-edit");
	f.audit("#rule-editor");
	f.cancel();
}

TEST_CASE("the project rule editor has no untranslated text in pseudo mode", "[ui]")
{
	Fixture f;
	const std::string title = ui::pseudoLocalize("Rule Editor");
	f.open("project-menu", "project.ruleEditor");
	CHECK(f.text("#rule-editor-title") == ui::pseudoLocalize("Project Rule Editor"));
	CHECK(f.documentTitle() == title);
	f.audit("#rule-editor");

	// The fixed choices of the project rule editor's tables; preset names stay user data.
	f.click("#rule-editor-insert-filter");
	f.click("#rule-editor-insert-action");
	f.audit("#rule-editor");
	f.choose("#rule-editor-filter-1-target", -1); // media type
	f.audit("#rule-editor");
	f.choose("#rule-editor-filter-1-target", 6); // property
	f.audit("#rule-editor");
	f.choose("#rule-editor-action-1-target", 2);     // track operation
	f.choose("#rule-editor-action-1-operation", 21); // time domain
	f.audit("#rule-editor");

	f.choose("#rule-editor-preset", f.presetIndex("Deselect/All", "projectRules.presets"));
	f.write("#rule-editor-name", "Pseudo rules");
	f.click("#rule-editor-save");
	CHECK(f.app.waitUntil([&] { return f.text("#rule-editor-message") == ui::pseudoLocalize("Preset saved"); }));
	f.audit("#rule-editor-message");
	f.cancel();
}
