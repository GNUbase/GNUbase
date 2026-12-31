// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/options.h"
#include "testutils/fakeui.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/localization.h"
#include "ui/pseudolocale.h"
#include "ui/stringtable.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/StringUtilities.h>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;
using test::translatedTree;

TEST_CASE("localization coverage finds every literal id in UI sources and feature documentation", "[unit]")
{
	const std::filesystem::path root = std::filesystem::path(GNUBASE_RESOURCES_DIR).parent_path();
	const ui::StringTable strings(root / "resources/strings/en.json");
	const std::regex uses(
		R"re(data-i18n(?:-title|-document-title|-label|-help)?=["']([^"']+)["']|\.(?:text|plural)\(\s*"([^"]+)"|\btranslate\s*\{\s*id\s*=\s*["']([^"']+)["']|\blocalizedRml\(\s*\w+,\s*"([^"]+)"|"(notices\.[\w.]+)")re");
	size_t found = 0;
	for (const char* folder : {"src/ui", "src/app", "resources/ui", "docs/features"})
		for (const auto& file : std::filesystem::recursive_directory_iterator(root / folder))
		{
			const auto extension = file.path().extension();
			if (extension != ".cpp" && extension != ".h" && extension != ".rml" && extension != ".lua" &&
				extension != ".md")
				continue;
			const std::string source = test::readText(file.path());
			for (auto it = std::sregex_iterator(source.begin(), source.end(), uses); it != std::sregex_iterator(); ++it)
				for (size_t group = 1; group < it->size(); ++group)
					if ((*it)[group].matched)
					{
						const std::string id = (*it)[group].str();
						INFO(file.path().filename().string() << ": " << id);
						CHECK(strings.contains(id));
						++found;
					}
		}
	CHECK(found >= 20);
}

TEST_CASE("RML localization inserts plain text and tooltips and leaves unknown ids visible", "[unit]")
{
	const test::TempDir folder;
	const auto file = folder.path() / "en.json";
	std::ofstream(file) << R"({"literal":"<b>Save & Close</b>","tip":"Open {name}"})";
	ui::StringTable strings(file);
	strings.setPseudoLocalized(true);
	test::FakeUi fake{{{1, "Monitor", {0, 0, 1024, 600}, {0, 0, 1024, 600}, 1.0F}}};
	ui::registerLocalization(fake.rmlui, strings);
	const ui::Window& window = fake.shell.open({});
	auto* document = window.context().LoadDocumentFromMemory(R"(<rml><head/><body data-i18n-document-title="literal">
		<button id="plain" data-i18n="literal" data-i18n-title="literal">replaced</button>
		<button id="unknown" data-i18n="missing.id"/>
		<div id="parent" data-i18n="literal"><span data-i18n="literal"/></div></body></rml>)");
	REQUIRE(document != nullptr);
	const Rml::Element* plain = document->GetElementById("plain");
	REQUIRE(plain != nullptr);
	REQUIRE(plain->GetNumChildren() == 1);
	const auto* text = dynamic_cast<const Rml::ElementText*>(plain->GetFirstChild());
	REQUIRE(text != nullptr);
	CHECK(text->GetText() == ui::pseudoLocalize("<b>Save & Close</b>"));
	CHECK(plain->GetAttribute<std::string>("title", "") == text->GetText());
	CHECK(document->GetTitle() == text->GetText());
	CHECK(document->GetElementById("unknown")->GetInnerRML() == "missing.id");
	CHECK(document->GetElementById("parent")->GetNumChildren() == 1);
}

TEST_CASE("RML localization translates an element that isn't in a document yet", "[unit]")
{
	// As the inspector does with its contents. Making the text through the missing document only fails visibly under
	// the undefined behavior sanitizer.
	const test::TempDir folder;
	const auto file = folder.path() / "en.json";
	std::ofstream(file) << R"({"literal":"<b>Save & Close</b>"})";
	const ui::StringTable strings(file);
	test::FakeUi fake{{{1, "Monitor", {0, 0, 1024, 600}, {0, 0, 1024, 600}, 1.0F}}};
	const ui::Window& window = fake.shell.open({});
	auto* document = window.context().LoadDocumentFromMemory("<rml><head/><body/></rml>");
	REQUIRE(document != nullptr);
	Rml::ElementPtr detached = document->CreateElement("div");
	REQUIRE(detached);
	detached->SetInnerRML(R"(<span data-i18n="literal"/>)");
	REQUIRE(detached->GetOwnerDocument() == nullptr);
	ui::localize(*detached, strings);
	const Rml::Element* added = document->AppendChild(std::move(detached));
	REQUIRE(added->GetNumChildren() == 1);
	const auto* text = dynamic_cast<const Rml::ElementText*>(added->GetFirstChild()->GetFirstChild());
	REQUIRE(text != nullptr);
	CHECK(text->GetText() == "<b>Save & Close</b>");
}

TEST_CASE("localizedRml encodes the message and puts each argument, as literal text, in a user data span", "[unit]")
{
	const test::TempDir folder;
	const auto file = folder.path() / "en.json";
	std::ofstream(file) << R"({"twice":"{name} & {name}? <{other}>","none":"Plain",
		"counted":{"one":"{name}: {count} thing","other":"{name}: {count} things"}})";
	ui::StringTable strings(file);
	const std::string user = R"(<span data-i18n-user="">)";
	const std::string markup = user + "a&lt;b&gt; &amp; &quot;c&quot;</span>";
	CHECK(ui::localizedRml(strings, "twice", {{"name", R"(a<b> & "c")"}, {"other", "x"}}) ==
		markup + " &amp; " + markup + "? &lt;" + user + "x</span>&gt;");
	CHECK(ui::localizedRml(strings, "none", {}) == "Plain");
	CHECK(ui::localizedRml(strings, "counted", 1, {{"name", "Song"}}) == user + "Song</span>: 1 thing");
	CHECK(ui::localizedRml(strings, "counted", 2, {{"name", "Song"}}) == user + "Song</span>: 2 things");

	// Pseudo mode transforms the message, never the arguments.
	strings.setPseudoLocalized(true);
	const std::string pseudo = ui::pseudoLocalize("{name} & {name}? <{other}>");
	std::string expected = Rml::StringUtilities::EncodeRml(pseudo);
	for (const auto& [placeholder, span] :
		{std::pair{std::string("{name}"), markup}, std::pair{std::string("{other}"), user + "x</span>"}})
		for (size_t at = expected.find(placeholder); at != std::string::npos; at = expected.find(placeholder, at))
			expected.replace(at, placeholder.size(), span);
	CHECK(ui::localizedRml(strings, "twice", {{"name", R"(a<b> & "c")"}, {"other", "x"}}) == expected);

	// The table's literal text shows in an element as it is.
	test::FakeUi fake{{{1, "Monitor", {0, 0, 1024, 600}, {0, 0, 1024, 600}, 1.0F}}};
	const ui::Window& window = fake.shell.open({});
	auto* document = window.context().LoadDocumentFromMemory(R"(<rml><head/><body><div id="message"/></body></rml>)");
	REQUIRE(document != nullptr);
	strings.setPseudoLocalized(false);
	Rml::Element* message = document->GetElementById("message");
	message->SetInnerRML(ui::localizedRml(strings, "twice", {{"name", R"(a<b> & "c")"}, {"other", "x"}}));
	for (const Rml::Element* span : {message->GetChild(0), message->GetChild(2), message->GetChild(4)})
	{
		REQUIRE(span != nullptr);
		CHECK(span->HasAttribute("data-i18n-user"));
	}
	const auto* literal = dynamic_cast<const Rml::ElementText*>(message->GetChild(0)->GetChild(0));
	REQUIRE(literal != nullptr);
	CHECK(literal->GetText() == R"(a<b> & "c")");
}

TEST_CASE("RML localization translates a drop-down list's options and the selected one it shows", "[unit]")
{
	const test::TempDir folder;
	const auto file = folder.path() / "en.json";
	std::ofstream(file) << R"({"first":"Insert Bars","second":"Delete Bars"})";
	ui::StringTable strings(file);
	strings.setPseudoLocalized(true);
	test::FakeUi fake{{{1, "Monitor", {0, 0, 1024, 600}, {0, 0, 1024, 600}, 1.0F}}};
	ui::registerLocalization(fake.rmlui, strings);
	const ui::Window& window = fake.shell.open({});
	auto* document = window.context().LoadDocumentFromMemory(R"(<rml><head/><body>
		<select id="list"><option value="1" data-i18n="first"/><option value="2" selected="selected" data-i18n="second"/>
		<option value="3">3</option></select></body></rml>)");
	REQUIRE(document != nullptr);
	auto* list = dynamic_cast<Rml::ElementFormControlSelect*>(document->GetElementById("list"));
	REQUIRE(list != nullptr);
	REQUIRE(list->GetNumOptions() == 3);
	CHECK(list->GetOption(0)->GetInnerRML() == ui::pseudoLocalize("Insert Bars"));
	CHECK(list->GetOption(1)->GetInnerRML() == ui::pseudoLocalize("Delete Bars"));
	CHECK(list->GetOption(2)->GetInnerRML() == "3");
	CHECK(list->GetValue() == "2");
}

TEST_CASE("the pseudo UI audit rejects ordinary words and unknown ids while allowing user data", "[unit]")
{
	CHECK(!translatedTree(Json{{"text", "Reload"}}));
	CHECK(!translatedTree(Json{{"text", "console.unknown"}}));
	CHECK(!translatedTree(Json{{"text", "[Reload]"}}));
	CHECK(!translatedTree(Json{{"attributes", {{"title", "Run"}}}}));
	CHECK(!translatedTree(Json{{"options", {{{"value", "insert"}, {"text", "Insert Bars"}}}}}));
	CHECK(translatedTree(Json{{"options", {{{"value", "4"}, {"text", "1/4"}}}}}));
	// A list that mixes fixed entries with user names marks only the names: the fixed entries are still audited.
	const Json fixedEntry = {{"value", "0"}, {"text", "No Bus"}};
	const Json userName = {{"value", "1"}, {"text", "Drums"}, {"userData", true}};
	CHECK(translatedTree(Json{{"options", {userName}}}));
	CHECK(!translatedTree(Json{{"options", {fixedEntry, userName}}}));
	CHECK(translatedTree(Json{{"options", {{{"value", "0"}, {"text", ui::pseudoLocalize("No Bus")}}, userName}}}));
	const Json userSpan = {{"tag", "span"}, {"attributes", {{"data-i18n-user", ""}}}, {"text", "Song"}};
	CHECK(translatedTree(Json{{"tag", "div"},
		{"children", {{{"text", "["}}, userSpan, {{"text", ui::pseudoLocalize("already exists").substr(1)}}}}}));
	CHECK(!translatedTree(
		Json{{"tag", "div"}, {"children", {{{"text", "["}}, userSpan, {{"text", "already exists]"}}}}}));
	CHECK(translatedTree(Json{{"text", ui::pseudoLocalize("Reload")}}));
	CHECK(translatedTree(Json{{"attributes", {{"data-i18n-user", ""}}}, {"text", "User's script"}}));
}

TEST_CASE("the script console has no untranslated UI text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 600}, true);
	const auto error = app.lua().run(R"(
		assert(gnubase.ui.translate{id="selection.tracks", count=2} == "[2 ŧŕåçķš šéļéçŧéð ~~~~~~~]")
	)",
		"localization");
	INFO(error.value_or(""));
	REQUIRE(!error.has_value());
	app.keys().run("window.scriptConsole", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.shell().find(app.appUi().scriptConsoleWindow()) != nullptr; }));
	const ui::WindowId window = app.appUi().scriptConsoleWindow();
	app.ui().screenshot(window, {});
	const auto audit = [&app, window]
	{
		const Json elements = app.ui().dom(window, "#script-console", 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements.dump());
		CHECK(translatedTree(elements[0]));
	};
	audit();
	const auto reload = [&app, window]
	{ app.ui().click(window, {"#script-reload", 0, std::nullopt}, ui::MouseButton::Left, 1, {}); };
	reload();
	audit();
	const Json names = app.ui().dom(window, ".script-row .name", 0).at("elements");
	REQUIRE(!names.empty());
	CHECK(names.front().at("text") == "add-audio-tracks");
	const Json windows = app.ui().windows().at("windows");
	for (const Json& open : windows)
		if (open.at("id") == window)
			CHECK(open.at("documents").at(0).at("title") == ui::pseudoLocalize("Script Console"));
	std::filesystem::remove(app.engine().settingsDirectory() / "scripts/add-audio-tracks.lua");
	std::filesystem::remove(app.engine().settingsDirectory() / "scripts/list-tracks.lua");
	reload();
	audit();
	CHECK(app.ui().dom(window, "#script-list", 0).at("elements").at(0).at("text") == ui::pseudoLocalize("No scripts"));
}

TEST_CASE("Lua localization returns English text and visible unknown ids and validates counted lookups", "[ui]")
{
	test::UiApp app({1024, 600});
	const auto error = app.lua().run(R"(
		assert(gnubase.ui.translate{id="common.save", arguments={}} == "Save")
		assert(gnubase.ui.translate{id="missing.id"} == "missing.id")
		assert(gnubase.ui.translate{id="selection.tracks", count=0} == "0 tracks selected")
		assert(gnubase.ui.translate{id="selection.tracks", count=1} == "1 track selected")
		for _, count in ipairs{-1, 1.5, true, "2"} do
			assert(not pcall(gnubase.ui.translate, {id="selection.tracks", count=count}))
		end
		assert(not pcall(gnubase.ui.translate, {id="common.save", typo=true}))
		assert(not pcall(gnubase.ui.translate, {id="common.save", arguments={unused="x"}}))
	)",
		"localization");
	INFO(error.value_or(""));
	CHECK(!error.has_value());
}

TEST_CASE("the UI speaks the language of ui.language after a restart (#172)", "[ui]")
{
	test::UiApp app({1000, 700});
	app.appUi().showProject();
	const auto text = [&app](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements").at(0).value("text", std::string()); };
	const auto preferences = [&app]
	{
		app.keys().run("dialog.preferences", Json::object(), app.main(), nullptr);
		REQUIRE(
			app.waitUntil([&app] { return !app.ui().dom(std::nullopt, "#preferences", 0).at("elements").empty(); }));
	};
	CHECK(text("#menu-bar button[menu=file-menu]") == "File");
	preferences();
	const Json list = app.ui().dom(std::nullopt, "#pref-ui-language", 0).at("elements").at(0);
	CHECK(list.at("value") == "en");
	CHECK(list.at("options").at(0).at("text") == "English");
	CHECK(list.at("options").at(1).at("text") == "Deutsch");

	app.call("settings.set", {{"key", "ui.language"}, {"value", "de"}});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(text("#menu-bar button[menu=file-menu]") == "File"); // not before the restart
	app.restart();
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(text("#menu-bar button[menu=file-menu]") == "Datei");
	CHECK(app.appUi().strings().plural("selection.tracks", 2) == "2 Spuren ausgewählt");
	preferences();
	CHECK(text("#preferences .dialog-titlebar") == "Programmeinstellungen");
	CHECK(!app.lua().run(R"(assert(gnubase.ui.translate{id="common.cancel"} == "Abbrechen"))", "test").has_value());
	// What a translation lacks stays English.
	CHECK(app.appUi().strings().text("mixdown.title") == "Export Audio Mixdown");

	// A language there is no translation for is English.
	app.call("settings.set", {{"key", "ui.language"}, {"value", "../de"}});
	app.restart();
	app.appUi().showProject();
	CHECK(text("#menu-bar button[menu=file-menu]") == "File");
}
