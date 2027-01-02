// SPDX-License-Identifier: GPL-3.0-or-later
// The UI's styling rules (CLAUDE.md, "UI conventions"; #53): C++ and Lua code never set a style property such as a
// color, font, border or spacing. They change an element's classes and pseudo-classes, and the style sheets decide how
// each state looks. Code may set only geometry that comes from data, such as a position, a size or a transform, and,
// in the files listed below, background-color to a color that is user data, such as the color a color picker picks.
// Nor do documents and the shared style sheets name a theme: ui::Themes gives them the active one
// (docs/features/themes.md).
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace
{
	// The properties code may set: where an element is and how big, from data.
	const std::set<std::string>& geometry()
	{
		static const std::set<std::string> properties = {"left", "top", "right", "bottom", "width", "height",
			"transform", "transform-origin", "transform-origin-x", "transform-origin-y"};
		return properties;
	}

	// The color properties a file may set to colors that are user data: background-color only, and only where the
	// color is the data itself: the color picker's field (its hue) and swatches, the track colors of the track list
	// and the mixer's strips, the swatches of the project's color set in the color menu and the project colors setup
	// dialog (#94) and the color tool's color on its button, the sound slots' colors of an articulation map in the
	// Articulations lane and in the map setup's slot swatches (#1112, #3381), the drum pads' colors (#1567), the key
	// and list editors' events in the colors of the Event Colors menu (their velocities', pitches', channels', parts'
	// or sound slots') with the swatches of the event colors setup dialog (#553), the note expressions' Parameter
	// Colors on the inspector's swatch and the key editor's expression lines (#2120), the level meters' color handles
	// (#2024), the swatches of the track's color in the inspector and the selected event's in the info line (#1316),
	// and a device panel's background objects' colors (#877). Event colors are data that <event-lanes> draws
	// (docs/features/canvas.md), not a style property.
	std::set<std::string> dataColors(const std::filesystem::path& file)
	{
		static const std::set<std::string> files = {"articulation-maps.rml", "audioparteditor.cpp", "colorwidgets.cpp",
			"colormenu.cpp", "controllerlanes.cpp", "devicepanels.cpp", "drummachinepanel.cpp", "event-colors.rml",
			"infoline.cpp", "inspector.cpp", "keyeditor.cpp", "listeditor.cpp", "metercolors.cpp",
			"midi-device-panel.rml", "midi-panel-editor.rml", "mixer.cpp", "project-colors.rml", "tracklist.cpp"};
		if (files.count(file.filename().string()) != 0)
			return {"background-color"};
		return {};
	}

	// RmlUi's property id, e.g. TransformOriginX, as the RCSS property name, transform-origin-x.
	std::string propertyName(const std::string& id)
	{
		std::string name;
		for (const char c : id)
		{
			if (std::isupper(static_cast<unsigned char>(c)) != 0 && !name.empty())
				name += '-';
			name += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}
		return name;
	}

	// Where the code sets a style property other than geometry, as "line N: <what>". Code in C++ calls
	// Element::SetProperty with a property name or id, or sets the style attribute; Lua scripts use RmlUi's Lua
	// API, element.style.<name>, element.style["<name>"], SetProperty and SetAttribute. The patterns run over the
	// whole text, not line by line, so a call that clang-format wraps after its parenthesis is read in full; a finding
	// is reported at the line where the call starts.
	std::vector<std::string> styleViolations(const std::string& code, const std::set<std::string>& colors = {})
	{
		static const std::regex setProperty(
			R"re(\bSetProperty\s*\(\s*(?:"([a-zA-Z-]+)"|(?:Rml::)?PropertyId::(\w+)|([^,)]*)))re");
		static const std::regex luaStyle(
			R"re(\.style\s*(?:\.\s*([a-zA-Z_]+)|\[\s*["']([a-zA-Z-]+)["']\s*\])\s*=[^=])re");
		static const std::regex styleAttribute(R"re(SetAttribute\s*\(\s*["']style["'])re");
		static const std::regex space(R"(\s+)");

		std::vector<std::pair<std::ptrdiff_t, std::string>> found;
		const auto report = [&](const std::smatch& match, const std::string& what)
		{ found.emplace_back(match.position(0), what); };
		const auto allowed = [&](const std::string& property)
		{ return geometry().count(property) != 0 || colors.count(property) != 0; };

		for (std::sregex_iterator it(code.begin(), code.end(), setProperty), last; it != last; ++it)
		{
			const std::smatch& match = *it;
			if (match[1].matched || match[2].matched)
			{
				const std::string property = match[1].matched ? match[1].str() : propertyName(match[2].str());
				if (!allowed(property))
					report(match, "sets the style property " + property);
			}
			else
			{
				// The argument on one line, however it is wrapped.
				const std::string argument = std::regex_replace(match[3].str(), space, " ");
				report(match, "sets a style property it doesn't name: " + argument);
			}
		}
		for (std::sregex_iterator it(code.begin(), code.end(), luaStyle), last; it != last; ++it)
		{
			std::string property = (*it)[1].matched ? (*it)[1].str() : (*it)[2].str();
			for (char& c : property)
				if (c == '_')
					c = '-';
			if (!allowed(property))
				report(*it, "sets the style property " + property);
		}
		for (std::sregex_iterator it(code.begin(), code.end(), styleAttribute), last; it != last; ++it)
			report(*it, "sets the style attribute");

		std::sort(found.begin(), found.end());
		std::vector<std::string> result;
		for (const auto& [position, what] : found)
		{
			const auto line = std::count(code.begin(), code.begin() + position, '\n') + 1;
			result.push_back("line " + std::to_string(line) + ": " + what);
		}
		return result;
	}

	// The files in the folder and below with one of the extensions.
	std::vector<std::filesystem::path> files(
		const std::filesystem::path& folder, const std::set<std::string>& extensions)
	{
		std::vector<std::filesystem::path> result;
		for (const auto& entry : std::filesystem::recursive_directory_iterator(folder))
			if (entry.is_regular_file() && extensions.count(entry.path().extension().string()) != 0)
				result.push_back(entry.path());
		return result;
	}

	std::filesystem::path sourceTree()
	{
		return std::filesystem::path(GNUBASE_RESOURCES_DIR).parent_path();
	}
}

TEST_CASE("the style check finds code that sets a style property, but allows geometry from data", "[unit]")
{
	CHECK(styleViolations(R"code(element->SetProperty("color", "#ff0000");)code") ==
		std::vector<std::string>{"line 1: sets the style property color"});
	CHECK(styleViolations("\n\tbox->SetProperty(Rml::PropertyId::BorderTopWidth, Rml::Property(1, Rml::Unit::PX));") ==
		std::vector<std::string>{"line 2: sets the style property border-top-width"});
	CHECK(styleViolations(R"code(e->SetProperty(name, value);)code") ==
		std::vector<std::string>{"line 1: sets a style property it doesn't name: name"});
	CHECK(styleViolations(R"code(e->SetAttribute("style", "padding: 4dp");)code") ==
		std::vector<std::string>{"line 1: sets the style attribute"});
	CHECK(styleViolations("element.style.font_size = '13dp'") ==
		std::vector<std::string>{"line 1: sets the style property font-size"});
	CHECK(styleViolations(R"code(element.style["background-color"] = "red")code") ==
		std::vector<std::string>{"line 1: sets the style property background-color"});
	CHECK(styleViolations(R"code(element:SetProperty("margin-left", "4dp"))code") ==
		std::vector<std::string>{"line 1: sets the style property margin-left"});

	// Geometry from data, reading styles, and changing classes and pseudo-classes are fine.
	CHECK(styleViolations(R"code(event->SetProperty(Rml::PropertyId::Left, Rml::Property(x, Rml::Unit::DP));)code")
			.empty());
	CHECK(styleViolations(R"code(fader->SetProperty("transform", "translateY(12dp)");)code").empty());
	CHECK(styleViolations("AudioUnitSetProperty(unit, id, scope, 0, &value, size);").empty()); // no element's
	CHECK(styleViolations("knob.style.transform = 'rotate(45deg)'").empty());
	CHECK(styleViolations("if element.style.color == 'red' then end").empty());
	CHECK(styleViolations(R"code(element->SetClass("muted", true); element->SetPseudoClass("checked", true);)code")
			.empty());

	// Colors that are data, where a file may show them.
	CHECK(styleViolations(R"code(swatch->SetProperty("background-color", picked);)code", {"background-color"}).empty());
}

TEST_CASE("the style check reads calls that clang-format wraps over several lines", "[unit]")
{
	// Found at the line where the call starts, by name or id, and the attribute too.
	CHECK(styleViolations("int a;\nelement->SetProperty(\n\t\"color\",\n\tRml::Property(red));") ==
		std::vector<std::string>{"line 2: sets the style property color"});
	CHECK(styleViolations("box->SetProperty(\n\tRml::PropertyId::BorderTopWidth, Rml::Property(1, Rml::Unit::PX));") ==
		std::vector<std::string>{"line 1: sets the style property border-top-width"});
	CHECK(styleViolations("e->SetAttribute(\n\t\"style\", \"padding: 4dp\");") ==
		std::vector<std::string>{"line 1: sets the style attribute"});
	CHECK(styleViolations("element.style\n\t.font_size = '13dp'") ==
		std::vector<std::string>{"line 1: sets the style property font-size"});
	CHECK(styleViolations("e->SetProperty(\n\tname,\n\tvalue);") ==
		std::vector<std::string>{"line 1: sets a style property it doesn't name: name"});
	// Several findings in the order of the text.
	CHECK(
		styleViolations("e->SetAttribute(\"style\", s);\nelement.style.color = c\ne->SetProperty(\n\"margin\", m);") ==
		std::vector<std::string>{"line 1: sets the style attribute", "line 2: sets the style property color",
			"line 3: sets the style property margin"});

	// Geometry and colors that are data stay allowed when wrapped.
	CHECK(
		styleViolations("event->SetProperty(\n\tRml::PropertyId::Left,\n\tRml::Property(x, Rml::Unit::DP));").empty());
	CHECK(styleViolations("fader->SetProperty(\n\t\"transform\", \"translateY(12dp)\");").empty());
	CHECK(styleViolations("swatch->SetProperty(\n\t\"background-color\",\n\tpicked);", {"background-color"}).empty());
	CHECK(styleViolations("swatch->SetProperty(\n\t\"background-color\",\n\tpicked);") ==
		std::vector<std::string>{"line 1: sets the style property background-color"});
	CHECK(styleViolations("if element.style.color\n\t== 'red' then end").empty());
}

TEST_CASE("GNUbase's C++ and Lua code style elements through classes, never through style properties", "[unit]")
{
	std::vector<std::filesystem::path> code = files(sourceTree() / "src", {".cpp", ".h", ".lua"});
	// Documents have Lua in their scripts and event handlers.
	for (const std::filesystem::path& file : files(sourceTree() / "resources", {".lua", ".rml"}))
		code.push_back(file);
	for (const std::filesystem::path& file : files(sourceTree() / "tests" / "lua", {".lua"}))
		code.push_back(file);
	CHECK(code.size() > 100);
	for (const std::filesystem::path& file : code)
	{
		INFO(file);
		CHECK(styleViolations(gnubase::test::readText(file), dataColors(file)).empty());
	}
}

TEST_CASE("documents and the shared style sheets never name a theme", "[unit]")
{
	const std::filesystem::path resources(GNUBASE_RESOURCES_DIR);
	for (const std::filesystem::path& file : files(resources, {".rml", ".rcss"}))
	{
		if (file.parent_path().parent_path() == resources / "themes")
			continue; // a theme's own style sheet
		INFO(file);
		const std::string text = gnubase::test::readText(file);
		CHECK(text.find("themes/") == std::string::npos);
		CHECK(text.find("(theme:") == std::string::npos);
	}
}

TEST_CASE("the shared style sheets and themes match no element of any kind by the one before it", "[unit]")
{
	// Every document gets these sheets (docs/features/themes.md). RmlUi looks for rules by an element's tag, id and
	// classes, so it checks a rule such as ".row > * + *" for every element of every window, and each check searches
	// the element's siblings: the options of a long drop-down list, thousands with a sampler track's parameters, took
	// seconds each time the window was styled again. A flex container's gap needs no such rule.
	const std::regex anyAfterSibling(R"re([+~]\s*[*:\[])re");
	const std::filesystem::path resources(GNUBASE_RESOURCES_DIR);
	size_t checked = 0;
	for (const char* folder : {"styles", "themes"})
		for (const std::filesystem::path& file : files(resources / folder, {".rcss"}))
		{
			INFO(file);
			std::string rules = gnubase::test::readText(file);
			for (size_t at = rules.find("/*"); at != std::string::npos; at = rules.find("/*", at))
			{
				const size_t end = rules.find("*/", at + 2);
				rules.erase(at, end == std::string::npos ? end : end + 2 - at);
			}
			CHECK(!std::regex_search(rules, anyAfterSibling));
			++checked;
		}
	CHECK(checked > 4);
}
