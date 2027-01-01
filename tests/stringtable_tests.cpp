// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/log.h"
#include "testutils/testutils.h"
#include "ui/pseudolocale.h"
#include "ui/stringtable.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;

namespace
{
	struct Catalog
	{
		test::TempDir folder;
		std::filesystem::path file = folder.path() / "en.json";

		explicit Catalog(const std::string& json)
		{
			std::ofstream out(file, std::ios::binary);
			out << json;
			out.close();
			REQUIRE(out.good());
		}
	};
}

TEST_CASE("string tables look up English messages and substitute named arguments once", "[unit]")
{
	const Catalog catalog(R"({"save":"Save", "empty":"", "open":"Open {name}?", "unicode":"Größe 音",
		"repeat":"{name}: {name}", "order":"{second} before {first}", "identifier":"{_name2}"})");
	const ui::StringTable strings(catalog.file);
	CHECK(strings.text("save") == "Save");
	CHECK(strings.text("empty").empty());
	CHECK(strings.text("unicode") == "Größe 音");
	CHECK(strings.text("identifier", {{"_name2", "Mix"}}) == "Mix");
	CHECK(strings.text("open", {{"name", "Größe 音 <mix> & {other}"}}) == "Open Größe 音 <mix> & {other}?");
	CHECK(strings.text("repeat", {{"name", "{name}"}}) == "{name}: {name}");
	CHECK(strings.text("order", {{"first", "A"}, {"second", "B"}}) == "B before A");
	CHECK(strings.text("open", {{"name", ""}}) == "Open ?");
}

TEST_CASE("string tables select English one only for one and supply the plural count", "[unit]")
{
	const Catalog catalog(R"({"tracks":{"one":"{count} track in {name}","other":"{count} tracks in {name}"},
		"choice":{"one":"One selected","other":"Several selected"}})");
	const ui::StringTable strings(catalog.file);
	CHECK(strings.plural("tracks", 0, {{"name", "Mix"}}) == "0 tracks in Mix");
	CHECK(strings.plural("tracks", 1, {{"name", "Mix"}}) == "1 track in Mix");
	CHECK(strings.plural("tracks", 2, {{"name", "Mix"}}) == "2 tracks in Mix");
	CHECK(strings.plural("tracks", 21, {{"name", "Mix"}}) == "21 tracks in Mix");
	CHECK(strings.plural("tracks", std::numeric_limits<uint64_t>::max(), {{"name", "Mix"}}) ==
		"18446744073709551615 tracks in Mix");
	CHECK(strings.plural("choice", 1) == "One selected");
	CHECK(strings.plural("choice", 0) == "Several selected");
}

TEST_CASE("pseudo string tables transform templates before inserting user data", "[unit]")
{
	const Catalog catalog(R"({"save":"Save", "empty":"", "open":"Open {name}?",
		"tracks":{"one":"{count} track in {name}","other":"{count} tracks in {name}"}})");
	ui::StringTable strings(catalog.file);
	strings.setPseudoLocalized(true);
	CHECK(strings.text("save") == ui::pseudoLocalize("Save"));
	CHECK(strings.text("empty").empty());
	std::string expected = ui::pseudoLocalize("Open {name}?");
	expected.replace(expected.find("{name}"), 6, "My {mix} 音 & <track>");
	CHECK(strings.text("open", {{"name", "My {mix} 音 & <track>"}}) == expected);
	for (uint64_t count = 0; count <= 2; ++count)
	{
		expected = ui::pseudoLocalize(count == 1 ? "{count} track in {name}" : "{count} tracks in {name}");
		expected.replace(expected.find("{count}"), 7, std::to_string(count));
		expected.replace(expected.find("{name}"), 6, "My Mix");
		CHECK(strings.plural("tracks", count, {{"name", "My Mix"}}) == expected);
	}
	strings.setPseudoLocalized(false);
	CHECK(strings.text("save") == "Save");
}

TEST_CASE("string tables report wrong lookup kinds and argument mistakes", "[unit]")
{
	const Catalog catalog(R"({"save":"Save", "open":"Open {name}?",
		"tracks":{"one":"{count} track","other":"{count} tracks"}})");
	const ui::StringTable strings(catalog.file);
	CHECK_THROWS_WITH(strings.text("tracks"), ContainsSubstring("tracks"));
	CHECK_THROWS_WITH(strings.plural("save", 1), ContainsSubstring("save"));
	CHECK_THROWS_WITH(strings.text("open"), ContainsSubstring("name"));
	CHECK_THROWS_WITH(strings.text("open", {{"name", "Mix"}, {"typo", "x"}}), ContainsSubstring("typo"));
	CHECK_THROWS_WITH(strings.plural("tracks", 2, {{"count", "1"}}), ContainsSubstring("count"));
}

TEST_CASE("unknown string ids stay visible and warn once per id across plain and plural lookup", "[unit]")
{
	const Catalog catalog(R"({"save":"Save"})");
	const auto log = catalog.folder.path() / "lookup.log";
	const logging::Session session(log);
	ui::StringTable strings(catalog.file);
	for (int repeat = 0; repeat < 3; ++repeat)
	{
		CHECK(strings.text("missing.message") == "missing.message");
		CHECK(strings.plural("missing.message", 2, {{"unused", "value"}}) == "missing.message");
	}
	strings.setPseudoLocalized(true);
	CHECK(strings.text("missing.message") == "missing.message");
	CHECK(strings.plural("missing.other", 0) == "missing.other");
	logging::flush();
	const std::string written = test::readText(log);
	for (const std::string id : {"missing.message", "missing.other"})
	{
		const size_t first = written.find(id);
		REQUIRE(first != std::string::npos);
		CHECK(written.find(id, first + id.size()) == std::string::npos);
	}
}

TEST_CASE("string tables reject invalid catalogs with the file and entry in the diagnostic", "[unit]")
{
	for (const char* json : {"null", "[]", "{}", "{ broken", R"({"bad":42})", R"({"bad":null})", R"({"bad":[]})",
			 R"({"bad":true})", R"({"bad":{"one":"A"}})", R"({"bad":{"other":"B"}})",
			 R"({"bad":{"one":1,"other":"B"}})", R"({"bad":{"one":"A","other":"B","few":"C"}})",
			 R"({"bad":{"one":"{name}","other":"{count}"}})", R"({"":"A"})", R"({"bad":"A","bad":"B"})",
			 R"({"bad":{"one":"A","one":"B","other":"C"}})", R"({"bad":"{"})", R"({"bad":"}"})", R"({"bad":"{}"})",
			 R"({"bad":"{nested{a}}"})", R"({"bad":"{two words}"})", R"({"bad":"{1name}"})"})
	{
		INFO(json);
		const Catalog catalog(json);
		CHECK_THROWS_WITH(ui::StringTable(catalog.file), ContainsSubstring("en.json"));
	}
	const Catalog catalog(R"({"bad":"Open {name"})");
	CHECK_THROWS_WITH(ui::StringTable(catalog.file), ContainsSubstring("bad") && ContainsSubstring("en.json"));
	CHECK_THROWS_WITH(ui::StringTable(catalog.folder.path() / "missing.json"), ContainsSubstring("missing.json"));
}

TEST_CASE("the shipped English string table provides common UI actions and counted selections", "[unit]")
{
	ui::StringTable strings(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json");
	CHECK(strings.text("common.cancel") == "Cancel");
	CHECK(strings.text("common.close") == "Close");
	CHECK(strings.text("common.ok") == "OK");
	CHECK(strings.text("common.save") == "Save");
	CHECK(strings.plural("selection.tracks", 1) == "1 track selected");
	CHECK(strings.plural("selection.tracks", 2) == "2 tracks selected");
	strings.setPseudoLocalized(true);
	CHECK(strings.text("common.cancel") == ui::pseudoLocalize("Cancel"));
}

TEST_CASE("a translation replaces the messages it has and leaves out those that don't fit (#172)", "[unit]")
{
	const Catalog catalog(
		R"({"save":"Save","open":"Open {name}?","tracks":{"one":"{count} track","other":"{count} tracks"},
		"close":"Close","quit":"Quit"})");
	const auto translation = catalog.folder.path() / "de.json";
	std::ofstream(translation, std::ios::binary) << R"({"open":"{name} öffnen?","save":"{what} speichern",
		"tracks":{"one":"{count} Spur","other":"{count} Spuren"},"close":{"one":"a","other":"b"},"gone":"Weg","quit":7})";
	ui::StringTable strings(catalog.file);
	const std::vector<std::string> problems = strings.translate(translation);
	CHECK(strings.text("open", {{"name", "Mix"}}) == "Mix öffnen?");
	CHECK(strings.plural("tracks", 1) == "1 Spur");
	CHECK(strings.plural("tracks", 0) == "0 Spuren");
	CHECK(strings.text("save") == "Save"); // another argument
	CHECK(strings.text("close") == "Close");
	CHECK(strings.text("quit") == "Quit");
	REQUIRE(problems.size() == 4);
	CHECK_THAT(problems[0], ContainsSubstring("close"));
	CHECK_THAT(problems[1], ContainsSubstring("gone"));

	std::ofstream(translation, std::ios::binary) << "{";
	CHECK_THROWS_WITH(strings.translate(translation), ContainsSubstring("de.json"));
	CHECK(strings.text("open", {{"name", "Mix"}}) == "Mix öffnen?");
}

TEST_CASE("every translation shipped fits the English messages, in their order (#172)", "[unit]")
{
	const auto folder = std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings";
	const std::vector<ui::Language> languages = ui::languages(folder);
	REQUIRE(languages.size() >= 2);
	CHECK(languages.front().id == "en");
	CHECK(languages.front().name == "English");
	const auto ids = [&folder](const std::string& language)
	{
		const auto messages = nlohmann::ordered_json::parse(test::readText(folder / (language + ".json")));
		std::vector<std::string> found;
		for (const auto& item : messages.items())
			found.push_back(item.key());
		return found;
	};
	const std::vector<std::string> english = ids("en");
	for (size_t i = 1; i < languages.size(); ++i)
	{
		INFO(languages[i].id);
		ui::StringTable strings(folder / "en.json");
		CHECK(strings.translate(folder / (languages[i].id + ".json")) == std::vector<std::string>());
		CHECK(strings.text("language.name") == languages[i].name);
		// tools/translations.py puts them in the English order.
		auto at = english.begin();
		for (const std::string& id : ids(languages[i].id))
		{
			INFO(id);
			at = std::find(at, english.end(), id);
			REQUIRE(at != english.end());
		}
	}
}
