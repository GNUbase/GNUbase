// SPDX-License-Identifier: GPL-3.0-or-later
// The project window's info line (ui::InfoLine, docs/features/inspector.md) in pseudo mode: the labels, tooltips,
// buttons and sections of the line and of its Set up pane come from the string table, whatever the selection shows
// (#52, docs/features/localization.md). The line's fields and edits are in tests/rangeinfoline_ui_tests.cpp and the
// arranger's in tests/arranger_ui_tests.cpp.
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/eventdisplay.h"
#include "ui/markers.h"
#include "ui/pseudolocale.h"
#include "ui/signaturetrack.h"
#include "uiapp.h"

#include <RmlUi/Core/Element.h>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;

	// The project window in pseudo mode, with the info line shown.
	struct Window
	{
		Window() : app({1400, 900}, true), display(app.appUi().showProject())
		{
			app.setDpRatio(1.0F);
			app.appUi().docking().setVisible("project", "infoLine", true);
			app.shell().step(std::chrono::milliseconds(0));
			for (const char* strip : {"#info-line"})
				REQUIRE(!elements(1, strip).empty());
		}

		Json elements(int depth, const std::string& selector)
		{
			return app.ui().dom(std::nullopt, selector, depth).at("elements");
		}

		// The info line comes from the table whether or not its fields can be seen: what a selection doesn't show has
		// its labels and tooltips too.
		void audit(const std::string& selector)
		{
			const Json found = elements(32, selector);
			REQUIRE(found.size() == 1);
			Json shown = found.at(0);
			reveal(shown);
			INFO(selector << ": " << shown.dump());
			CHECK(test::translatedTree(shown));
		}

		std::string label(const std::string& field)
		{
			const Json found = elements(0, "#info-line [info-field=" + field + "] .info-label");
			REQUIRE(found.size() == 1);
			return found.at(0).value("text", std::string());
		}

		bool hasClass(const std::string& selector, const std::string& name)
		{
			const Json found = elements(0, selector);
			REQUIRE(found.size() == 1);
			const Json classes = found.at(0).value("classes", Json::array());
			return std::find(classes.begin(), classes.end(), name) != classes.end();
		}

		void click(const std::string& selector, int count = 1)
		{
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

	private:
		static void reveal(Json& node)
		{
			if (!node.is_object())
				return;
			if (node.contains("visible"))
				node["visible"] = true;
			if (const auto children = node.find("children"); children != node.end())
				for (Json& child : *children)
					reveal(child);
		}

	public:
		test::UiApp app;
		ui::EventDisplay& display;
	};
}

TEST_CASE("the info line and its setup pane have no untranslated text in pseudo mode", "[ui]")
{
	Window window;
	const auto pseudo = [](const char* text) { return ui::pseudoLocalize(text); };

	// Nothing selected: the line says so, and the setup pane lists every section by its name.
	REQUIRE(window.app.waitUntil([&] { return window.hasClass("#info-line", "empty"); }));
	window.audit("#info-line");
	window.audit("#info-line-setup");
	CHECK(window.label("name") == pseudo("Name"));
	CHECK(window.label("releaseVelocity") == pseudo("Off Velocity"));

	// A part selected shows its own fields.
	const uint64_t track =
		window.app.call("track.add", {{"type", "midi"}, {"name", "Keys"}}).at("track").at("id").get<uint64_t>();
	const uint64_t part =
		window.app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 4 * g_quarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	const auto showsEvents = [&window]
	{ return !window.hasClass("#info-line", "empty") && !window.hasClass("#info-line", "markers"); };
	// The display drops a selected part that its project doesn't have yet.
	REQUIRE(window.app.waitUntil([&window] { return window.display.project().at("midiParts").size() == 1; }));
	window.display.select({part});
	REQUIRE(window.app.waitUntil(showsEvents));
	window.audit("#info-line");

	// A marker names the first two fields after itself (p. 430): Description and Position.
	window.app.call("track.add", {{"type", "marker"}});
	const uint64_t marker =
		window.app.call("marker.add", {{"position", 0}, {"name", "Intro"}}).at("marker").at("id").get<uint64_t>();
	REQUIRE(window.app.waitUntil([&window]
		{ return window.app.appUi().markerLines() != nullptr && !window.app.appUi().markerLines()->loading(); }));
	window.app.appUi().markerLines()->pick({marker});
	window.app.shell().step(std::chrono::milliseconds(0));
	// The line shows the marker once its own selection has arrived, which labels the first two fields after it.
	REQUIRE(window.app.waitUntil([&window, &pseudo] { return window.label("name") == pseudo("Description"); }));
	CHECK(window.label("start") == pseudo("Position"));
	window.audit("#info-line");

	// A time signature event shows its signature and the bar it is in (pp. 163, 321).
	window.app.call("track.add", {{"type", "signature"}});
	window.app.call("signature.add", {{"bar", 2}, {"numerator", 3}, {"denominator", 4}});
	ui::SignatureRow& row = window.app.appUi().signatureLane()->row();
	const auto signatures = [&row]
	{
		Rml::ElementList found;
		row.element()->QuerySelectorAll(found, ".signature-event");
		return found;
	};
	REQUIRE(window.app.waitUntil([&] { return signatures().size() == 2 && row.element()->GetOffsetHeight() > 0.0F; }));
	window.click(".signature-row .signature-event");
	REQUIRE(window.app.waitUntil([&window, &pseudo] { return window.label("name") == pseudo("Sign."); }));
	CHECK(window.hasClass("#info-line", "signatures"));
	CHECK(window.label("start") == pseudo("Bar"));
	window.audit("#info-line");

	// A selection range names its own fields (pp. 287-288).
	window.display.setTool(ui::Tool::RangeSelection);
	window.display.setRange(ui::RangeSelection{0, 2 * g_quarter, {track}});
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(window.app.waitUntil([&window] { return window.hasClass("#info-line", "range"); }));
	REQUIRE(window.app.waitUntil([&window, &pseudo] { return window.label("start") == pseudo("Range Start"); }));
	CHECK(window.label("end") == pseudo("Range End"));
	CHECK(window.label("length") == pseudo("Range Length"));
	window.audit("#info-line");
}
