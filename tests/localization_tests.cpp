// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/options.h"
#include "testutils/fakeui.h"
#include "testutils/testutils.h"
#include "ui/localization.h"
#include "ui/pseudolocale.h"
#include "ui/stringtable.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementText.h>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	// User-authored text is explicitly marked; all other visible words and tooltips must be pseudo-localized.
	bool translated(const std::string& text)
	{
		const bool hasLetters = std::any_of(
			text.begin(), text.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); });
		const bool hasUnicode = std::any_of(text.begin(), text.end(), [](unsigned char c) { return c >= 128; });
		return !hasLetters && (!hasUnicode || (text.front() == '[' && text.back() == ']'));
	}

	bool translatedTree(const Json& node)
	{
		const Json attributes = node.value("attributes", Json::object());
		if (!node.value("visible", true) || attributes.contains("data-i18n-user"))
			return true;
		if (!translated(attributes.value("title", std::string())) || !translated(node.value("text", std::string())))
			return false;
		const Json children = node.value("children", Json::array());
		return std::all_of(children.begin(), children.end(), translatedTree);
	}
}

TEST_CASE("localization coverage finds every literal id in UI sources and feature documentation", "[unit]")
{
	const std::filesystem::path root = std::filesystem::path(GNUBASE_RESOURCES_DIR).parent_path();
	const ui::StringTable strings(root / "resources/strings/en.json");
	const std::regex uses(
		R"re(data-i18n(?:-title|-document-title)?=["']([^"']+)["']|\.(?:text|plural)\(\s*"([^"]+)"|\btranslate\s*\{\s*id\s*=\s*["']([^"']+)["'])re");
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

TEST_CASE("the pseudo UI audit rejects ordinary words and unknown ids while allowing user data", "[unit]")
{
	CHECK(!translatedTree(Json{{"text", "Reload"}}));
	CHECK(!translatedTree(Json{{"text", "console.unknown"}}));
	CHECK(!translatedTree(Json{{"text", "[Reload]"}}));
	CHECK(!translatedTree(Json{{"attributes", {{"title", "Run"}}}}));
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
