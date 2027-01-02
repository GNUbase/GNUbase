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
#include "ui/markers.h"
#include "ui/pseudolocale.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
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
		explicit Fixture(bool pseudoLocalized = true)
			: app{{1024, 720}, pseudoLocalized}, display(app.appUi().showProject())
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

		// Chooses a drop-down list's option by the value the engine knows it by.
		void choose(const std::string& select, const std::string& value)
		{
			int from = 0;
			int to = -1;
			const Json list = test::selectOptions(app, select);
			for (size_t i = 0; i < list.size(); ++i)
			{
				if (list[i].at("selected").get<bool>())
					from = static_cast<int>(i);
				if (list[i].at("value") == value)
					to = static_cast<int>(i);
			}
			REQUIRE(to >= 0);
			choose(select, to - from);
		}

		// The fixture's part, as project.get has it.
		Json partJson()
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("midiParts"))
				if (each.at("id") == part)
					return each;
			return {};
		}

		// The pitches of its notes, and their positions in project ticks, in the order the part has them.
		std::vector<int> pitches()
		{
			std::vector<int> found;
			const Json part = partJson();
			for (const Json& note : part.at("notes"))
				found.push_back(note.at("pitch").get<int>());
			std::sort(found.begin(), found.end());
			return found;
		}

		std::vector<int64_t> positions()
		{
			std::vector<int64_t> found;
			const Json part = partJson();
			for (const Json& note : part.at("notes"))
				found.push_back(note.at("position").get<int64_t>());
			std::sort(found.begin(), found.end());
			return found;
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

		// Chooses a preset in the presets browser, which the Preset field opens (#3375): the search narrows its tree
		// to the preset, whose row the browser then shows.
		void preset(const std::string& name)
		{
			click("#rule-editor-preset");
			REQUIRE(app.waitUntil([this] { return shown("#preset-browser"); }));
			app.shell().step(std::chrono::milliseconds(0)); // its Lua fills it when it shows
			write("#preset-browser-search", name);
			app.ui().key(std::nullopt, "Return");
			app.shell().step(std::chrono::milliseconds(0));
			click("listitem[value=\"preset:" + name + "\"]");
			click("#preset-browser-ok");
			REQUIRE(app.waitUntil([this] { return elements("#preset-browser").empty(); }));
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

		test::UiApp app;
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
	f.preset("Select/Notes above C3");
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
	f.choose("#rule-editor-action-1-operation", 22); // time domain
	f.audit("#rule-editor");
	f.choose("#rule-editor-action-1-operation", 2); // folder, whose fold states show
	f.audit("#rule-editor");

	f.preset("Deselect/All");
	f.write("#rule-editor-name", "Pseudo rules");
	f.click("#rule-editor-save");
	CHECK(f.app.waitUntil([&] { return f.text("#rule-editor-message") == ui::pseudoLocalize("Preset saved"); }));
	f.audit("#rule-editor-message");
	f.cancel();
}

namespace
{
	// An element of the main window's documents, for what the DOM tools don't show.
	Rml::Element* rmlElement(test::UiApp& app, const std::string& selector)
	{
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (Rml::Element* found = context.GetDocument(i)->QuerySelector(selector))
				return found;
		return nullptr;
	}

	// A drop-down list's choices, as the DOM tools have them, and whether they hold a value; the value it shows.
	bool offers(const Json& choices, const std::string& value)
	{
		return std::any_of(
			choices.begin(), choices.end(), [&value](const Json& choice) { return choice.at("value") == value; });
	}

	std::string chosen(const Json& choices)
	{
		for (const Json& choice : choices)
			if (choice.at("selected").get<bool>())
				return choice.at("value").get<std::string>();
		return {};
	}
}

TEST_CASE("the rule editor finds a part's events by the property a line names", "[ui]")
{
	Fixture f;
	f.app.call("event.set", {{"events", Json::array({f.part})}, {"mute", true}});
	const std::string line = "#rule-editor-filter-1-";
	const auto choose = [&f](const std::string& select, const std::string& value)
	{
		int from = 0;
		int to = -1;
		const Json list = test::selectOptions(f.app, select);
		for (size_t i = 0; i < list.size(); ++i)
		{
			if (list[i].at("selected").get<bool>())
				from = static_cast<int>(i);
			if (list[i].at("value") == value)
				to = static_cast<int>(i);
		}
		REQUIRE(to >= 0);
		f.choose(select, to - from);
	};
	f.display.select({f.part});
	f.open("midi-menu", "midi.ruleEditor");
	f.click("#rule-editor-insert-filter");

	// A property line has the two property conditions and the event's properties, and takes them by itself.
	choose(line + "target", "property");
	const Json conditions = test::selectOptions(f.app, line + "condition");
	CHECK(conditions.size() == 2);
	CHECK(offers(conditions, "propertyIsSet"));
	CHECK(offers(conditions, "propertyIsNotSet"));
	CHECK(!offers(conditions, "equal"));
	CHECK(chosen(test::selectOptions(f.app, line + "condition")) == "propertyIsSet");
	const Json properties = test::selectOptions(f.app, line + "p1");
	CHECK(properties.size() == 4);
	CHECK(chosen(properties) == "isMuted");
	CHECK(offers(properties, "isQuantized"));
	CHECK(offers(properties, "hasArticulation"));
	CHECK(offers(properties, "hasExpression"));
	f.audit("#rule-editor");

	// Select finds the muted part's three notes and says how many.
	choose("#rule-editor-function", "select");
	f.click("#rule-editor-apply");
	const std::string found = pseudo("{count} events found", {{"count", "3"}});
	CHECK(f.app.waitUntil([&] { return f.text("#rule-editor-message") == found; }));
	f.cancel();
}

TEST_CASE("the rule editor's position and length lines take the transport's conditions and a time base", "[ui]")
{
	// The conditions that need the transport (reference manual pp. 1414-1415, 1436) and the base of a position or a
	// length (#3375) are the dialog's own, in both editors, in pseudo mode too, whose texts are longer than English.
	Fixture f;
	const std::string line = "#rule-editor-filter-1-";
	// Picks a drop-down list's choice from the one it shows.
	const auto choose = [&f](const std::string& select, const std::string& value)
	{
		int from = 0;
		int to = -1;
		const Json list = test::selectOptions(f.app, select);
		for (size_t i = 0; i < list.size(); ++i)
		{
			if (list[i].at("selected").get<bool>())
				from = static_cast<int>(i);
			if (list[i].at("value") == value)
				to = static_cast<int>(i);
		}
		REQUIRE(to >= 0);
		f.choose(select, to - from);
	};
	// The longest line's last field ends inside the dialog it is in.
	const auto fits = [&f](const std::string& last)
	{
		Rml::Element* field = rmlElement(f.app, last);
		Rml::Element* dialog = rmlElement(f.app, "#rule-editor");
		REQUIRE(field != nullptr);
		REQUIRE(dialog != nullptr);
		INFO(last);
		CHECK(
			field->GetAbsoluteLeft() + field->GetOffsetWidth() <= dialog->GetAbsoluteLeft() + dialog->GetClientWidth());
	};

	f.display.select({f.part});
	f.open("midi-menu", "midi.ruleEditor");
	f.click("#rule-editor-insert-filter");

	// A type line has neither the base nor a condition that needs the transport.
	CHECK(f.elements(line + "timeBase").empty());
	CHECK(!offers(test::selectOptions(f.app, line + "condition"), "beforeCursor"));

	// A position line offers both, and the base its parameters are in.
	choose(line + "target", "position");
	CHECK(offers(test::selectOptions(f.app, line + "condition"), "beforeCursor"));
	CHECK(offers(test::selectOptions(f.app, line + "condition"), "exactlyMatchingCycle"));
	CHECK(offers(test::selectOptions(f.app, line + "condition"), "insideSelectedMarker"));
	const Json bases = test::selectOptions(f.app, line + "timeBase");
	CHECK(bases.size() == 4);
	CHECK(offers(bases, "ticks"));
	CHECK(offers(bases, "seconds"));
	CHECK(offers(bases, "samples"));
	CHECK(offers(bases, "frames"));
	CHECK(chosen(bases) == "ticks");
	fits(line + "join");

	// A condition that tests the transport has no parameters of its own: its fields go, the base stays.
	choose(line + "condition", "beforeCursor");
	CHECK(f.elements(line + "p1").empty());
	CHECK(f.elements(line + "p2").empty());
	CHECK(!f.elements(line + "timeBase").empty());
	fits(line + "join");

	// A length line keeps the base and the values' own conditions, as a length has no place in the project, and
	// takes a condition the new target has.
	choose(line + "target", "length");
	CHECK(!offers(test::selectOptions(f.app, line + "condition"), "beforeCursor"));
	CHECK(chosen(test::selectOptions(f.app, line + "condition")) == "equal");
	CHECK(!f.elements(line + "p1").empty());
	CHECK(!f.elements(line + "timeBase").empty());
	fits(line + "join");
	choose(line + "condition", "bigger");
	choose(line + "target", "position");
	CHECK(chosen(test::selectOptions(f.app, line + "condition")) == "bigger");
	choose(line + "condition", "beforeCursor");
	choose(line + "target", "length");
	CHECK(chosen(test::selectOptions(f.app, line + "condition")) == "equal");

	// Applying with a selected cycle marker: the notes in its zone are found, as in the project rule editor
	// (docs/features/midi-rules.md). The notes are at 0, 480 and 840 ticks, and the marker's zone holds the first two.
	const uint64_t markers = f.app.call("track.add", {{"type", "marker"}}).at("track").at("id").get<uint64_t>();
	const uint64_t marker = f.app
								.call("marker.add",
									{{"type", "cycle"}, {"track", markers}, {"position", 0},
										{"end", 640 * (g_quarter / 480)}, {"name", "Verse"}})
								.at("marker")
								.at("id")
								.get<uint64_t>();
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().markerLines()->markers().markers.size() == 1; }));
	f.app.appUi().markerLines()->pick({marker});
	REQUIRE(f.app.waitUntil([&] { return f.app.appUi().markerLines()->selection() == std::vector<uint64_t>{marker}; }));
	choose(line + "target", "position");
	choose(line + "condition", "insideSelectedMarker");
	choose("#rule-editor-function", "select");
	f.click("#rule-editor-apply");
	const std::string found = pseudo("{count} events found", {{"count", "2"}});
	CHECK(f.app.waitUntil([&] { return f.text("#rule-editor-message") == found; }));
	f.cancel();

	// The project rule editor's lines alike.
	f.open("project-menu", "project.ruleEditor");
	f.click("#rule-editor-insert-filter");
	CHECK(f.elements(line + "timeBase").empty());
	choose(line + "target", "position");
	CHECK(offers(test::selectOptions(f.app, line + "condition"), "insideSelectedMarker"));
	CHECK(chosen(test::selectOptions(f.app, line + "timeBase")) == "ticks");
	fits(line + "join");
	choose(line + "target", "length");
	CHECK(!offers(test::selectOptions(f.app, line + "condition"), "beforeCursor"));
	CHECK(!f.elements(line + "timeBase").empty());
	fits(line + "join");
	f.cancel();
}

TEST_CASE("the rule editor's longest line fits its dialog", "[ui]")
{
	// In the English texts: a position line has both parameters and the base, the longest line the dialog has.
	Fixture f{false};
	const std::string line = "#rule-editor-filter-1-";
	const auto fits = [&f](const std::string& last)
	{
		Rml::Element* field = rmlElement(f.app, last);
		Rml::Element* dialog = rmlElement(f.app, "#rule-editor");
		REQUIRE(field != nullptr);
		REQUIRE(dialog != nullptr);
		INFO(last);
		CHECK(
			field->GetAbsoluteLeft() + field->GetOffsetWidth() <= dialog->GetAbsoluteLeft() + dialog->GetClientWidth());
	};

	f.display.select({f.part});
	f.open("midi-menu", "midi.ruleEditor");
	f.click("#rule-editor-insert-filter");
	f.choose(line + "target", -5); // position, from type
	REQUIRE(!f.elements(line + "timeBase").empty());
	fits(line + "join");
	f.cancel();

	f.open("project-menu", "project.ruleEditor");
	f.click("#rule-editor-insert-filter");
	f.choose(line + "target", 2); // position, from container type
	REQUIRE(!f.elements(line + "timeBase").empty());
	fits(line + "join");
	f.cancel();
}

TEST_CASE("the rule editor's last event line finds every other event of the part it runs on", "[ui]")
{
	// The target counts the events the run tests, from 1, and finds every x-th of them (reference manual pp. 1411,
	// 1415): it has the one condition and the event counter, and x in its parameter 2.
	Fixture f;
	const std::string line = "#rule-editor-filter-1-";
	f.display.select({f.part});
	f.open("midi-menu", "midi.ruleEditor");
	f.click("#rule-editor-insert-filter");
	f.choose(line + "target", "lastEvent");
	const Json conditions = test::selectOptions(f.app, line + "condition");
	CHECK(conditions.size() == 1);
	CHECK(chosen(conditions) == "everyOther");
	const Json counters = test::selectOptions(f.app, line + "p1");
	CHECK(counters.size() == 1);
	CHECK(chosen(counters) == "eventCounter");
	// A line that comes from another target brings its parameter 2 along, which is 0 there: a last event line
	// starts at 2, the second event, since the engine refuses a number below 1.
	CHECK(f.elements(line + "p2").at(0).at("value").get<std::string>() == "2");
	f.write(line + "p2", "2");
	f.audit("#rule-editor");

	// Delete takes the second of the part's notes, E3, and the fourth, which it has none of: C3 and G3 stay.
	f.choose("#rule-editor-function", "delete");
	f.click("#rule-editor-apply");
	CHECK(f.app.waitUntil([&] { return f.elements("#rule-editor").empty(); }));
	CHECK(f.app.waitUntil([&] { return f.pitches() == std::vector<int>{60, 67}; }));
}

TEST_CASE("the rule editor's Move to Cursor moves the notes to the transport's cursor", "[ui]")
{
	// Move to Cursor sets the position to the cursor (reference manual p. 1422), so its action line has no
	// parameters of its own. A quarter note is 24000 samples here, so the cursor is two beats in.
	Fixture f;
	const int64_t cursor = 2 * g_quarter;
	f.app.call("transport.locate", {{"position", 48000}});
	f.display.select({f.part});
	f.open("midi-menu", "midi.ruleEditor");
	f.click("#rule-editor-insert-action");
	f.choose("#rule-editor-action-1-target", "position");
	f.choose("#rule-editor-action-1-operation", "moveToCursor");
	f.audit("#rule-editor");
	CHECK(f.elements("#rule-editor-action-1-p1").empty());
	f.click("#rule-editor-apply");
	CHECK(f.app.waitUntil([&] { return f.elements("#rule-editor").empty(); }));
	CHECK(f.app.waitUntil([&] { return f.positions() == std::vector<int64_t>{cursor, cursor, cursor}; }));
}
