// SPDX-License-Identifier: GPL-3.0-or-later
// The signature track in the UI (#156): the time signature events on the signature track's lane in the event display
// on the fake window system, following a real engine, the ruler across signature changes, and the time signature
// display of the tempo track editor in the app's UI.
#include "engine/engine.h"
#include "engine/time/signaturemap.h"
#include "testutils/fakeui.h"
#include "testutils/pseudoaudit.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/fonts.h"
#include "ui/markers.h"
#include "ui/rmlui.h"
#include "ui/shell.h"
#include "ui/signaturetrack.h"
#include "ui/stringtable.h"
#include "ui/timeformat.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using engine::Json;
using std::chrono::milliseconds;

namespace
{
	ui::Target point(double x, double y)
	{
		return {"", 0, ui::Point{static_cast<int>(x), static_cast<int>(y)}};
	}

	ui::Target centre(Rml::Element& element)
	{
		return point(element.GetAbsoluteLeft() + (element.GetOffsetWidth() / 2.0F),
			element.GetAbsoluteTop() + (element.GetOffsetHeight() / 2.0F));
	}

	Json change(int64_t bar, int numerator, int denominator)
	{
		return {{"bar", bar}, {"numerator", numerator}, {"denominator", denominator}};
	}

	// The event display with its signature lane, filling a 1000 by 400 window of the fake UI at a monitor scale of 1,
	// so that a dp is a pixel, following an engine on the dummy device.
	struct Fixture
	{
		Fixture()
		{
			ui.shell.eachStep([this] { return binding.update(); });
			step();
		}

		static ui::WindowSpec spec()
		{
			ui::Fonts(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "fonts").load();
			ui::WindowSpec spec;
			spec.bounds = ui::Rect{0, 0, 1000, 400};
			return spec;
		}

		Rml::ElementDocument& load() const
		{
			const std::string base = std::string(GNUBASE_RESOURCES_DIR) + "/styles/base.rcss";
			Rml::ElementDocument* document =
				window.context().LoadDocumentFromMemory(R"(<rml><head><link type="text/rcss" href=")" + base +
					R"("/><style>body { position: absolute; left: 0; top: 0; right: 0; bottom: 0; font-family: Inter; }
				#display { position: absolute; left: 0; top: 0; right: 0; bottom: 0; }</style></head>
				<body><div id="display" class="event-display"/></body></rml>)");
			REQUIRE(document != nullptr);
			document->Show();
			return *document;
		}

		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			const engine::Result result = engine::Client(engine).call(command, parameters);
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		void step() { ui.shell.step(milliseconds(0)); }

		bool waitUntil(const std::function<bool()>& done)
		{
			const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
			while (!done())
			{
				if (std::chrono::steady_clock::now() >= deadline)
					return false;
				ui.shell.step(milliseconds(5));
			}
			step();
			return true;
		}

		Json signatures() { return call("project.get").at("signatures"); }

		Rml::ElementList events() const
		{
			Rml::ElementList found;
			document.QuerySelectorAll(found, ".signature-row .signature-event");
			return found;
		}

		Rml::Element& row() const
		{
			Rml::Element* found = document.QuerySelector(".signature-row");
			REQUIRE(found != nullptr);
			return *found;
		}

		// A point on the row, at a time in seconds.
		ui::Target at(double seconds) const
		{
			const ui::TimelineView& view = display.view();
			Rml::Element& element = row();
			return point(element.GetAbsoluteLeft() + ((seconds - view.start) / view.scale),
				element.GetAbsoluteTop() + (element.GetOffsetHeight() / 2.0F));
		}

		void click(const ui::Target& target)
		{
			automation.click(std::nullopt, target, ui::MouseButton::Left, 1, {});
			step();
		}

		engine::Engine engine;
		test::FakeUi ui{{{1, "Monitor", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, 1.0F}}};
		ui::Window& window = ui.shell.open(spec());
		ui::EngineBinding binding{engine, [this] { ui.shell.wake(); }};
		Rml::ElementDocument& document = load();
		ui::ProjectReads reads{binding};
		ui::StringTable strings{std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json"};
		ui::EventDisplay display{engine, binding, reads, strings, *document.GetElementById("display")};
		ui::SignatureLane lane{display, binding, strings};
		ui::Automation automation{ui.shell};
	};

	Rml::ElementDocument& editorDocument(test::UiApp& app)
	{
		ui::Window* window = app.shell().find(app.appUi().tempoWindow());
		REQUIRE(window != nullptr);
		Rml::ElementDocument* document = window->context().GetDocument(0);
		REQUIRE(document != nullptr);
		return *document;
	}
}

TEST_CASE("signatures are typed as numerator and denominator", "[unit]")
{
	CHECK(ui::parseSignature("3/4") == std::make_pair(3, 4));
	CHECK(ui::parseSignature(" 7 / 8 ") == std::make_pair(7, 8));
	CHECK(!ui::parseSignature("3"));
	CHECK(!ui::parseSignature("3.5/4"));
	CHECK(!ui::parseSignature("x/4"));
}

TEST_CASE("the bars and beats ruler follows signature changes", "[unit]")
{
	// 4/4 for two bars, then 3/4: at 120 BPM bars start at 0, 2 and 4 seconds, then every 1.5 seconds.
	ui::TimeContext context;
	context.signatures = time::SignatureMap({{0, {4, 4}}, {2, {3, 4}}});
	std::vector<ui::RulerMark> marks;
	ui::rulerScale(ui::TimeFormat::BarsBeats, context).marks(0.0, 7.5, 0.1, marks);
	std::vector<std::pair<std::string, double>> bars;
	std::vector<double> beats;
	for (const ui::RulerMark& mark : marks)
		if (const auto dots = std::count(mark.label.begin(), mark.label.end(), '.'); !mark.label.empty() && dots == 0)
			bars.emplace_back(mark.label, mark.position);
		else if (dots == 1 && mark.label.rfind("4.", 0) == 0)
			beats.push_back(mark.position);
	CHECK(bars ==
		std::vector<std::pair<std::string, double>>{{"1", 0.0}, {"2", 2.0}, {"3", 4.0}, {"4", 5.5}, {"5", 7.0}});
	CHECK(beats == std::vector<double>{6.0, 6.5}); // bar 4 has three beats
}

TEST_CASE("the signature lane shows the time signature events, where clicks add, edit, move and erase them", "[unit]")
{
	Fixture fixture;
	fixture.call("track.add", {{"type", "audio"}});
	fixture.call("track.add", {{"type", "signature"}});
	fixture.call("signature.add", change(2, 3, 4));
	// Once the display has the signature track's lane.
	REQUIRE(fixture.waitUntil(
		[&fixture] { return fixture.events().size() == 2 && fixture.row().GetOffsetHeight() > 0.0F; }));

	// Over the signature track's lane, the second one, at the bars' starts.
	Rml::Element& row = fixture.row();
	CHECK(!row.IsClassSet("hidden"));
	const std::vector<double>& tops = fixture.display.laneTops();
	CHECK(row.GetAbsoluteTop() - fixture.document.QuerySelector("event-lanes.events")->GetAbsoluteTop() ==
		Approx(tops[1]));
	CHECK(row.GetOffsetHeight() == Approx(tops[2] - tops[1]));
	const ui::TimelineView& view = fixture.display.view();
	Rml::Element& second = *fixture.events()[1];
	CHECK(second.GetInnerRML() == "3/4");
	CHECK(second.GetAbsoluteLeft() - row.GetAbsoluteLeft() == Approx((4.0 - view.start) / view.scale).margin(1.0));

	// The draw tool adds an event at the nearest bar, bar 5 at 7 seconds, and opens it: Enter sets what is typed.
	fixture.display.setTool(ui::Tool::Draw);
	fixture.click(fixture.at(6.5));
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.signatures().size() == 3; }));
	CHECK(fixture.signatures()[2] == change(4, 3, 4));
	auto* field = dynamic_cast<Rml::ElementFormControl*>(fixture.document.QuerySelector(".signature-field"));
	REQUIRE(field != nullptr);
	REQUIRE(fixture.waitUntil([field] { return field->IsClassSet("shown"); }));
	CHECK(field->GetValue() == "3/4");
	fixture.automation.key(std::nullopt, "Mod+A");
	fixture.automation.text(std::nullopt, "5/8");
	fixture.automation.key(std::nullopt, "Enter");
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.signatures()[2] == change(4, 5, 8); }));
	CHECK(!field->IsClassSet("shown"));

	// A double click opens an event too.
	fixture.display.setTool(ui::Tool::ObjectSelection);
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.events().size() == 3; }));
	fixture.automation.click(std::nullopt, centre(*fixture.events()[1]), ui::MouseButton::Left, 2, {});
	fixture.step();
	REQUIRE(fixture.waitUntil([field] { return field->IsClassSet("shown"); }));
	CHECK(field->GetValue() == "3/4");
	fixture.automation.key(std::nullopt, "Mod+A");
	fixture.automation.text(std::nullopt, "6/8");
	fixture.automation.key(std::nullopt, "Enter");
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.signatures()[1] == change(2, 6, 8); }));

	// A drag moves the selected event to the nearest bar: from bar 5 at 7 seconds to 8, nearest to bar 6.
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.events().size() == 3; }));
	const double from = fixture.display.view().start +
		((fixture.events()[2]->GetAbsoluteLeft() - fixture.row().GetAbsoluteLeft()) * fixture.display.view().scale);
	fixture.automation.drag(std::nullopt, centre(*fixture.events()[2]), fixture.at(from + 1.0));
	fixture.step();
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.signatures()[2].at("bar") != 4; }));
	CHECK(fixture.signatures()[2] == change(5, 5, 8));
	CHECK(fixture.lane.row().selection() == std::vector<int64_t>{fixture.signatures()[2].at("bar").get<int64_t>()});

	// The erase tool removes events, but not the first.
	fixture.display.setTool(ui::Tool::Erase);
	fixture.click(centre(*fixture.events()[0]));
	fixture.click(centre(*fixture.events()[2]));
	REQUIRE(fixture.waitUntil([&fixture] { return fixture.signatures().size() == 2; }));
	CHECK(fixture.signatures()[0].at("bar") == 0);

	// Without a signature track the row is hidden.
	const uint64_t signatureTrack = fixture.call("project.get").at("tracks")[1].at("id").get<uint64_t>();
	fixture.call("track.remove", {{"track", signatureTrack}});
	REQUIRE(fixture.waitUntil([&row] { return row.IsClassSet("hidden"); }));
}

TEST_CASE("two presses on a time signature event open it only less than half a second apart", "[unit]")
{
	Fixture fixture;
	fixture.call("track.add", {{"type", "signature"}});
	fixture.call("signature.add", change(2, 3, 4));
	REQUIRE(fixture.waitUntil(
		[&fixture] { return fixture.events().size() == 2 && fixture.row().GetOffsetHeight() > 0.0F; }));
	const auto* field = dynamic_cast<Rml::ElementFormControl*>(fixture.document.QuerySelector(".signature-field"));
	REQUIRE(field != nullptr);
	// RmlUi's clock, which times the presses, stands still but for advance().
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true);
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });

	clock->advance(1.0);
	fixture.click(centre(*fixture.events()[1]));
	clock->advance(0.6);
	fixture.click(centre(*fixture.events()[1]));
	CHECK(!field->IsClassSet("shown"));
	clock->advance(0.4);
	fixture.click(centre(*fixture.events()[1]));
	CHECK(fixture.waitUntil([field] { return field->IsClassSet("shown"); }));
}

TEST_CASE("the tempo track editor's time signature display adds and edits time signature events", "[ui]")
{
	test::UiApp app{{1000, 600}};
	app.appUi().showProject();
	app.call("signature.add", change(2, 3, 4));
	app.ui().key(std::nullopt, "Mod+T");
	REQUIRE(app.waitUntil([&app] { return app.appUi().tempoEditor() != nullptr; }));
	const ui::WindowId window = app.appUi().tempoWindow();
	Rml::ElementDocument& document = editorDocument(app);
	const auto events = [&document]
	{
		Rml::ElementList found;
		document.QuerySelectorAll(found, "#signature-area .signature-event");
		return found;
	};
	REQUIRE(app.waitUntil([&events] { return events().size() == 2; }));

	// A click on an event selects it and shows it on the info line, where its signature changes.
	app.ui().click(window, centre(*events()[1]), ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&document] { return !document.GetElementById("signature-info")->IsClassSet("hidden"); }));
	CHECK(document.GetElementById("signature-position")->GetInnerRML() == "3");
	app.ui().click(window, {"#signature-value", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.ui().key(window, "Mod+A");
	app.ui().text(window, "7/8");
	app.ui().key(window, "Enter");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("signatures")[1] == change(2, 7, 8); }));

	// The draw tool adds one; Delete removes the selected ones.
	app.ui().click(window, {"#tempo-tool-draw", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	Rml::Element* area = document.GetElementById("signature-area");
	REQUIRE(area != nullptr);
	app.ui().click(window,
		point(area->GetAbsoluteLeft() + (area->GetOffsetWidth() * 0.6F),
			area->GetAbsoluteTop() + (area->GetOffsetHeight() / 2.0F)),
		ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("signatures").size() == 3; }));
	app.ui().click(window, {"#tempo-tool-select", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&events] { return events().size() == 3; }));
	// A press elsewhere in the row closes the field the new event opened. Over the whole project, bar 3 covers bar
	// 1's event.
	app.ui().click(window, centre(*events()[1]), ui::MouseButton::Left, 1, {});
	CHECK(!document.QuerySelector("#signature-area .signature-field")->IsClassSet("shown"));
	app.ui().click(window, centre(*events()[2]), ui::MouseButton::Left, 1, {"ctrl"});
	CHECK(app.appUi().tempoEditor()->signatures()->selection().size() == 2);
	app.ui().key(window, "Delete");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("signatures").size() == 1; }));
}

TEST_CASE(
	"on the project window's signature lane, Delete removes the selected events and a refused drag says why", "[ui]")
{
	test::UiApp app{{1000, 600}};
	app.appUi().showProject();
	app.call("track.add", {{"type", "signature"}});
	app.call("signature.add", change(2, 3, 4));
	app.call("signature.add", change(3, 3, 4));
	ui::SignatureRow& row = app.appUi().signatureLane()->row();
	const auto events = [&row]
	{
		Rml::ElementList found;
		row.element()->QuerySelectorAll(found, ".signature-event");
		return found;
	};
	REQUIRE(app.waitUntil([&] { return events().size() == 3 && row.element()->GetOffsetHeight() > 0.0F; }));
	const auto signatures = [&app] { return app.call("project.get").at("signatures"); };

	// A drag onto a bar that has an event is refused, and the display says why (#729).
	app.ui().drag(std::nullopt, centre(*events()[1]), centre(*events()[2]));
	app.shell().step(milliseconds(0));
	const Rml::Element* refusal = row.element()->GetOwnerDocument()->GetElementById("edit-refused");
	REQUIRE(refusal != nullptr);
	REQUIRE(app.waitUntil([refusal]
		{ return refusal->GetAttribute<Rml::String>("text", "").find("two time signature") != Rml::String::npos; }));
	CHECK(signatures()[1] == change(2, 3, 4));
	CHECK(row.selection() == std::vector<int64_t>{2});

	// A press on empty space in the row, between the first two events, deselects them.
	Rml::Element& first = *events()[0];
	app.ui().click(std::nullopt,
		point((first.GetAbsoluteLeft() + first.GetOffsetWidth() + events()[1]->GetAbsoluteLeft()) / 2.0F,
			first.GetAbsoluteTop() + (first.GetOffsetHeight() / 2.0F)),
		ui::MouseButton::Left, 1, {});
	app.shell().step(milliseconds(0));
	CHECK(row.selection().empty());

	// Delete and Backspace remove the selected ones, as in the tempo track editor.
	app.ui().click(std::nullopt, centre(*events()[1]), ui::MouseButton::Left, 1, {});
	app.shell().step(milliseconds(0));
	REQUIRE(row.selection() == std::vector<int64_t>{2});
	app.ui().key(std::nullopt, "Delete");
	REQUIRE(app.waitUntil([&] { return signatures().size() == 2; }));
	CHECK(signatures()[1].at("bar") == 3);
	REQUIRE(app.waitUntil([&] { return events().size() == 2; }));
	app.ui().click(std::nullopt, centre(*events()[1]), ui::MouseButton::Left, 1, {});
	app.shell().step(milliseconds(0));
	app.ui().key(std::nullopt, "Backspace");
	REQUIRE(app.waitUntil([&] { return signatures().size() == 1; }));
}

TEST_CASE("Insert Time Signature Event asks for a signature and adds an event at the cursor's bar", "[ui]")
{
	test::UiApp app{{1000, 600}};
	app.appUi().showProject();
	app.call("signature.add", change(2, 3, 4));
	// 5 seconds at 120 BPM: in bar 3, the 3/4 bar from 4 seconds.
	app.call("transport.locate", {{"position", 5 * 48000}});
	const auto value = [&app](const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 0).at("elements");
		return found.empty() ? std::string() : found[0].value("attributes", Json::object()).value("value", "");
	};
	const auto open = [&app]
	{ return !app.ui().dom(std::nullopt, "#insert-signature-dialog", 0).at("elements").empty(); };
	const auto type = [&app](const std::string& selector, const std::string& text)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
	};

	// The dialog starts at the signature at the cursor (reference manual p. 1469).
	app.keys().run("signature.insertAtCursor", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil(open));
	CHECK(value("#insert-signature-numerator") == "3");
	CHECK(value("#insert-signature-denominator") == "4");
	const Json ok = app.ui().dom(std::nullopt, "#insert-signature-ok", 0).at("elements");
	REQUIRE(ok.size() == 1);
	CHECK(ok[0].at("attributes").value("help", "") ==
		"Inserts a time signature event with this signature at the start of the bar the cursor is in.");

	// What isn't a signature says so and keeps it open.
	type("#insert-signature-numerator", "x");
	app.ui().click(std::nullopt, {"#insert-signature-ok", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json found = app.ui().dom(std::nullopt, "#insert-signature-message", 0).at("elements");
			return !found.empty() && found[0].value("text", std::string()).find("whole numbers") != std::string::npos;
		}));
	CHECK(open());

	type("#insert-signature-numerator", "7");
	type("#insert-signature-denominator", "8");
	app.ui().click(std::nullopt, {"#insert-signature-ok", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("signatures")[1] == change(2, 7, 8); }));
	REQUIRE(app.waitUntil([&open] { return !open(); }));
}

TEST_CASE("the tempo track editor's time signature display says why the engine refused an edit", "[ui]")
{
	test::UiApp app{{1000, 600}};
	app.appUi().showProject();
	const Json track = app.call("track.add", {{"type", "signature"}}).at("track").at("id");
	app.call("signature.add", change(2, 3, 4));
	app.call("track.set", {{"track", track}, {"lock", true}});
	app.ui().key(std::nullopt, "Mod+T");
	REQUIRE(app.waitUntil([&app] { return app.appUi().tempoEditor() != nullptr; }));
	const ui::WindowId window = app.appUi().tempoWindow();
	Rml::ElementDocument& document = editorDocument(app);
	const auto events = [&document]
	{
		Rml::ElementList found;
		document.QuerySelectorAll(found, "#signature-area .signature-event");
		return found;
	};
	REQUIRE(app.waitUntil([&events] { return events().size() == 2; }));

	// A drag of a time signature event while the signature track is locked (#729).
	Rml::Element& event = *events()[1];
	const float x = event.GetAbsoluteLeft() + (event.GetOffsetWidth() / 2.0F);
	const float y = event.GetAbsoluteTop() + (event.GetOffsetHeight() / 2.0F);
	app.ui().drag(window, point(x, y), point(x + 150.0F, y));
	const Rml::Element* refusal = document.GetElementById("edit-refused");
	REQUIRE(refusal != nullptr);
	REQUIRE(app.waitUntil(
		[refusal] { return refusal->GetAttribute<Rml::String>("text", "").find("locked") != Rml::String::npos; }));
	CHECK(app.call("project.get").at("signatures")[1] == change(2, 3, 4));
}

TEST_CASE("the project window selects time signature events, markers or a range, one at a time", "[ui]")
{
	test::UiApp app{{1000, 600}};
	ui::EventDisplay& display = app.appUi().showProject();
	const uint64_t signature = app.call("track.add", {{"type", "signature"}}).at("track").at("id").get<uint64_t>();
	const uint64_t audio = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	app.call("signature.add", change(2, 3, 4));
	app.call("signature.add", change(3, 3, 4));
	const uint64_t marker = app.call("marker.add", {{"position", "cursor"}}).at("marker").at("id").get<uint64_t>();
	ui::SignatureRow& row = app.appUi().signatureLane()->row();
	ui::MarkerLines& markers = *app.appUi().markerLines();
	const auto events = [&row]
	{
		Rml::ElementList found;
		row.element()->QuerySelectorAll(found, ".signature-event");
		return found;
	};
	REQUIRE(app.waitUntil([&] { return events().size() == 3 && row.element()->GetOffsetHeight() > 0.0F; }));
	REQUIRE(app.waitUntil([&markers] { return !markers.loading(); }));
	const auto signatures = [&app] { return app.call("project.get").at("signatures"); };
	const auto click = [&app](Rml::Element& element)
	{
		app.ui().click(std::nullopt, centre(element), ui::MouseButton::Left, 1, {});
		app.shell().step(milliseconds(0));
	};

	// A marker, then a time signature event: Delete removes the event, which was selected last.
	markers.pick({marker});
	REQUIRE(markers.selection() == std::vector<uint64_t>{marker});
	click(*events()[1]);
	REQUIRE(row.selection() == std::vector<int64_t>{2});
	CHECK(markers.selection().empty());
	app.ui().key(std::nullopt, "Delete");
	REQUIRE(app.waitUntil([&] { return signatures().size() == 2; }));
	CHECK(app.call("project.get").at("markers").size() == 1);

	// And the other way round: the marker selected deselects the event. (Clicks alternate between the events, as two
	// on one soon after each other open it.)
	REQUIRE(app.waitUntil([&] { return events().size() == 2; }));
	click(*events()[0]);
	REQUIRE(row.selection() == std::vector<int64_t>{0});
	markers.pick({marker});
	CHECK(row.selection().empty());

	// A time signature event, then a range: the range is what is selected.
	click(*events()[1]);
	REQUIRE(row.selection() == std::vector<int64_t>{3});
	app.keys().run("tool.rangeSelection", Json::object(), app.main(), nullptr);
	display.setRange(ui::RangeSelection{0, 48000, {audio}});
	app.shell().step(milliseconds(0));
	CHECK(row.selection().empty());
	app.ui().key(std::nullopt, "Delete");
	app.shell().step(milliseconds(0));
	CHECK(signatures().size() == 2);
	// An event selected ends the range.
	display.setRange(ui::RangeSelection{0, 48000, {audio}});
	app.shell().step(milliseconds(0));
	click(*events()[0]);
	REQUIRE(row.selection() == std::vector<int64_t>{0});
	CHECK(!display.range().has_value());

	// A lane that goes keeps none selected, so that Delete doesn't remove what nobody sees.
	app.call("track.remove", {{"track", signature}});
	REQUIRE(app.waitUntil([&row] { return row.element()->IsClassSet("hidden"); }));
	CHECK(row.selection().empty());
	app.ui().key(std::nullopt, "Delete");
	app.shell().step(milliseconds(0));
	CHECK(signatures().size() == 2);
}

TEST_CASE("the signature track's lane shows bars in its background, whatever the ruler's format", "[ui]")
{
	test::UiApp app{{1000, 600}};
	ui::EventDisplay& display = app.appUi().showProject();
	app.call("track.add", {{"type", "signature"}});
	app.call("signature.add", change(2, 3, 4));
	display.setRulerFormat(ui::TimeFormat::Seconds);
	ui::SignatureRow& row = app.appUi().signatureLane()->row();
	const auto bars = [&row]
	{
		Rml::ElementList found;
		row.element()->QuerySelectorAll(found, ".signature-bars .signature-bar");
		return found;
	};
	// A bar of 4/4 at 120 BPM lasts two seconds: zoomed so that it is 40 dp wide, every bar has a line.
	display.zoomTo(0.0, 50.0);
	REQUIRE(app.waitUntil([&] { return bars().size() > 4 && row.element()->GetOffsetHeight() > 0.0F; }));
	const ui::TimeContext& time = row.time();
	for (size_t i = 0; i < 4; ++i)
	{
		Rml::Element& bar = *bars()[i];
		const auto number = bar.GetAttribute<int64_t>("bar", -1);
		CHECK(number == static_cast<int64_t>(i));
		const double seconds = time.tempo.toSeconds(time.signatures.barStart(number));
		CHECK(bar.GetAbsoluteLeft() - row.element()->GetAbsoluteLeft() ==
			Approx((seconds - display.view().start) / display.view().scale).margin(1.0));
	}
	// Zoomed out, every few bars, at least 8 dp apart.
	display.zoomTo(0.0, 4000.0);
	REQUIRE(app.waitUntil([&] { return bars().size() > 1 && bars()[1]->GetAttribute<int64_t>("bar", 0) > 1; }));
	app.shell().step(milliseconds(0));
	CHECK(bars()[1]->GetAbsoluteLeft() - bars()[0]->GetAbsoluteLeft() >= 7.0F);
}

TEST_CASE("the signature lane copies, pastes, applies and resets the time signature events' click patterns", "[unit]")
{
	Fixture fixture;
	fixture.call("track.add", {{"type", "signature"}});
	// 4/4 at the first bar, a 3/4 event with a pattern of its own, two more 3/4 events and a 5/8 one; the project
	// clicks 5/8 in a pattern of its own.
	Json first = change(2, 3, 4);
	first["clickPattern"] = {1, 0, 3};
	fixture.call("signature.add", first);
	fixture.call("signature.add", change(4, 3, 4));
	fixture.call("signature.add", change(6, 3, 4));
	fixture.call("signature.add", change(8, 5, 8));
	fixture.call("metronome.setPattern", {{"numerator", 5}, {"denominator", 8}, {"accents", {1, 3, 3, 2, 3}}});
	ui::SignatureRow& row = fixture.lane.row();
	REQUIRE(fixture.waitUntil([&row] { return row.time().signatures.changes().size() == 5; }));
	// Each event's own pattern by bar, empty without one.
	const auto patterns = [&fixture]
	{
		std::vector<std::pair<int64_t, Json>> found;
		for (const Json& event : fixture.signatures())
			found.emplace_back(event.at("bar").get<int64_t>(), event.value("clickPattern", Json::array()));
		return found;
	};
	const auto steps = [&fixture] { return fixture.call("history.get").at("steps").size(); };
	const Json none = Json::array();
	const Json own = {1, 0, 3};
	// Waits for the patterns, then for the lane to have them.
	const auto expect = [&](const std::vector<std::pair<int64_t, Json>>& expected)
	{
		REQUIRE(fixture.waitUntil([&] { return patterns() == expected; }));
		REQUIRE(fixture.waitUntil(
			[&]
			{
				const std::vector<time::SignatureChange> changes = row.time().signatures.changes();
				return std::equal(changes.begin(), changes.end(), expected.begin(), expected.end(),
					[](const time::SignatureChange& change, const std::pair<int64_t, Json>& event)
					{ return Json(change.clickPattern) == event.second; });
			}));
	};
	expect({{0, none}, {2, own}, {4, none}, {6, none}, {8, none}});

	// Copy Click Pattern to Clipboard copies the selected event's pattern; Paste Click Pattern to Selected Signatures
	// gives it to the selected events, in one undo step.
	row.setSelection({2});
	fixture.lane.clickPatternOption("copyClickPattern");
	row.setSelection({4, 6});
	const size_t before = steps();
	fixture.lane.clickPatternOption("pasteClickPattern");
	expect({{0, none}, {2, own}, {4, own}, {6, own}, {8, none}});
	CHECK(steps() == before + 1);

	// Only into events of the copied event's signature: a 5/8 event among the selected ones pastes nowhere.
	row.setSelection({8});
	fixture.lane.clickPatternOption("resetClickPattern"); // nothing of its own to reset: no step
	row.setSelection({4, 8});
	fixture.lane.clickPatternOption("pasteClickPattern");
	fixture.step();
	CHECK(steps() == before + 1);

	// Reset Click Pattern to Default: the selected events click the project's pattern again.
	row.setSelection({4});
	fixture.lane.clickPatternOption("resetClickPattern");
	expect({{0, none}, {2, own}, {4, none}, {6, own}, {8, none}});

	// Apply Click Pattern to Equal Signatures: every event of the copied signature, whatever is selected.
	row.setSelection({});
	fixture.lane.clickPatternOption("applyClickPattern");
	expect({{0, none}, {2, own}, {4, own}, {6, own}, {8, none}});

	// An event without a pattern of its own copies the one it clicks: the project's for its signature, else the
	// default one.
	row.setSelection({8});
	fixture.lane.clickPatternOption("copyClickPattern");
	fixture.lane.clickPatternOption("pasteClickPattern");
	expect({{0, none}, {2, own}, {4, own}, {6, own}, {8, {1, 3, 3, 2, 3}}});
	row.setSelection({0});
	fixture.lane.clickPatternOption("copyClickPattern");
	fixture.lane.clickPatternOption("pasteClickPattern");
	expect({{0, {1, 2, 2, 2}}, {2, own}, {4, own}, {6, own}, {8, {1, 3, 3, 2, 3}}});

	// Reset without a selection resets every event, in one undo step.
	row.setSelection({});
	const size_t resetting = steps();
	fixture.lane.clickPatternOption("resetClickPattern");
	expect({{0, none}, {2, none}, {4, none}, {6, none}, {8, none}});
	CHECK(steps() == resetting + 1);
}

TEST_CASE("Signature Track Options in the track list copy and paste click patterns and say why they don't", "[ui]")
{
	test::UiApp app{{1000, 600}};
	const ui::EventDisplay& display = app.appUi().showProject();
	const Json track = app.call("track.add", {{"type", "signature"}}).at("track").at("id");
	Json own = change(2, 3, 4);
	own["clickPattern"] = {1, 0, 3};
	app.call("signature.add", own);
	app.call("signature.add", change(4, 3, 4));
	app.call("signature.add", change(6, 5, 8));
	ui::SignatureRow& row = app.appUi().signatureLane()->row();
	REQUIRE(app.waitUntil([&row] { return row.time().signatures.changes().size() == 4; }));
	Rml::ElementDocument& document = *display.eventArea().GetOwnerDocument();
	const auto options = [&document]
	{ return dynamic_cast<Rml::ElementFormControl*>(document.QuerySelector("select[control=signatureOptions]")); };
	REQUIRE(app.waitUntil([&options] { return options() != nullptr; }));
	// Chooses an option as the user does: opens the list and clicks the option.
	const auto choose = [&](const std::string& option)
	{
		app.ui().click(
			std::nullopt, {"select[control=signatureOptions]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(milliseconds(0));
		// An open drop-down lays its options out when drawn, also in a hidden test window.
		app.ui().screenshot(std::nullopt, {});
		auto* list = dynamic_cast<Rml::ElementFormControlSelect*>(options());
		REQUIRE(list != nullptr);
		Rml::Element* item = nullptr;
		for (int i = 0; i < list->GetNumOptions(); ++i)
			if (list->GetOption(i)->GetAttribute<Rml::String>("value", "") == option)
				item = list->GetOption(i);
		REQUIRE(item != nullptr);
		app.ui().click(std::nullopt, centre(*item), ui::MouseButton::Left, 1, {});
		app.shell().step(milliseconds(0));
	};
	const auto pattern = [&app](size_t event)
	{ return app.call("project.get").at("signatures").at(event).value("clickPattern", Json::array()); };
	const Rml::Element* refusal = document.GetElementById("edit-refused");
	REQUIRE(refusal != nullptr);
	const auto refused = [refusal](const std::string& text)
	{ return refusal->GetAttribute<Rml::String>("text", "").find(text) != Rml::String::npos; };

	// The arrow keys only move over the options while the list is open: none of them runs, not even Reset, which
	// without a selection would take every event's own pattern.
	row.setSelection({});
	const size_t steps = app.call("history.get").at("steps").size();
	app.ui().click(std::nullopt, {"select[control=signatureOptions]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(milliseconds(0));
	for (int i = 0; i < 4; ++i)
	{
		app.ui().key(std::nullopt, "Down");
		app.shell().step(milliseconds(0));
	}
	CHECK(options()->GetValue() == "resetClickPattern");
	CHECK(pattern(1) == Json{1, 0, 3});
	CHECK(app.call("history.get").at("steps").size() == steps);
	// Back up to the list's name, and the click that closes the list chooses nothing.
	for (int i = 0; i < 4; ++i)
		app.ui().key(std::nullopt, "Up");
	app.ui().click(std::nullopt, {"select[control=signatureOptions]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(milliseconds(0));
	CHECK(options()->GetValue().empty());
	CHECK(pattern(1) == Json{1, 0, 3});
	CHECK(app.call("history.get").at("steps").size() == steps);

	// Enter chooses the option the list is on: Copy without a selected event says why.
	app.ui().click(std::nullopt, {"select[control=signatureOptions]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(milliseconds(0));
	app.ui().key(std::nullopt, "Down");
	app.ui().key(std::nullopt, "Enter");
	app.shell().step(milliseconds(0));
	REQUIRE(app.waitUntil([&] { return refused("Select the time signature event"); }));
	CHECK(options()->GetValue().empty());

	// A click elsewhere closes the list without a choice, and it shows its name again: here a click on the lane, which
	// selects the 3/4 event with a pattern. Then the option the arrow keys left it on still chooses when clicked.
	const auto events = [&row]
	{
		Rml::ElementList found;
		row.element()->QuerySelectorAll(found, ".signature-event");
		return found;
	};
	REQUIRE(app.waitUntil([&events] { return events().size() == 4; }));
	app.ui().click(std::nullopt, {"select[control=signatureOptions]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(milliseconds(0));
	app.ui().key(std::nullopt, "Down");
	app.shell().step(milliseconds(0));
	CHECK(options()->GetValue() == "copyClickPattern");
	app.ui().click(std::nullopt, centre(*events()[1]), ui::MouseButton::Left, 1, {});
	app.shell().step(milliseconds(0));
	CHECK(options()->GetValue().empty());
	REQUIRE(row.selection() == std::vector<int64_t>{2});

	// A click on the option the arrow keys left the list on chooses it too: copy from that event, paste into the other
	// 3/4 event; the list shows its name again.
	app.ui().click(std::nullopt, {"select[control=signatureOptions]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(milliseconds(0));
	app.ui().key(std::nullopt, "Down");
	app.shell().step(milliseconds(0));
	REQUIRE(options()->GetValue() == "copyClickPattern");
	auto* list = dynamic_cast<Rml::ElementFormControlSelect*>(options());
	REQUIRE(list != nullptr);
	Rml::Element* copy = nullptr;
	for (int i = 0; i < list->GetNumOptions(); ++i)
		if (list->GetOption(i)->GetAttribute<Rml::String>("value", "") == "copyClickPattern")
			copy = list->GetOption(i);
	REQUIRE(copy != nullptr);
	app.ui().screenshot(std::nullopt, {}); // lays the open list's options out, as in choose
	app.ui().click(std::nullopt, centre(*copy), ui::MouseButton::Left, 1, {});
	app.shell().step(milliseconds(0));
	CHECK(options()->GetValue().empty());
	row.setSelection({4});
	choose("pasteClickPattern");
	REQUIRE(app.waitUntil([&] { return pattern(2) == Json{1, 0, 3}; }));
	CHECK(options()->GetValue().empty());

	// Into a 5/8 event: refused, with the reason in the event display.
	row.setSelection({6});
	choose("pasteClickPattern");
	REQUIRE(app.waitUntil([&] { return refused("3/4"); }));
	CHECK(pattern(3) == Json::array());

	// While the signature track is locked, the engine refuses it.
	app.call("track.set", {{"track", track}, {"lock", true}});
	row.setSelection({4});
	choose("resetClickPattern");
	REQUIRE(app.waitUntil([&] { return refused("locked"); }));
	CHECK(pattern(2) == Json{1, 0, 3});
}

TEST_CASE("the click pattern questions and the plus signs take their text from the string table", "[ui]")
{
	// #52, docs/features/localization.md: the Signature Track Options' refusals and the plus sign's tooltip come from
	// the clickPattern.* messages, so that a translation and pseudo mode reach them.
	test::UiApp app{{1000, 600}, true};
	const ui::EventDisplay& display = app.appUi().showProject();
	app.call("track.add", {{"type", "signature"}});
	Json own = change(1, 3, 4);
	own["clickPattern"] = {1, 0, 3};
	app.call("signature.add", own);
	app.call("signature.add", change(2, 5, 8));
	ui::SignatureLane& lane = *app.appUi().signatureLane();
	ui::SignatureRow& row = lane.row();
	REQUIRE(app.waitUntil([&row] { return row.time().signatures.changes().size() == 3; }));
	Rml::ElementDocument& document = *display.eventArea().GetOwnerDocument();
	const Rml::Element* refusal = document.GetElementById("edit-refused");
	REQUIRE(refusal != nullptr);
	const auto refusalText = [refusal] { return refusal->GetAttribute<Rml::String>("text", ""); };

	// Copy without a selected event, and paste with nothing copied: the display says why, translated.
	row.setSelection({});
	lane.clickPatternOption("copyClickPattern");
	REQUIRE(app.waitUntil([&refusalText] { return !refusalText().empty(); }));
	const Rml::String copiedNothing = refusalText();
	INFO(copiedNothing);
	CHECK(test::translated(copiedNothing));
	lane.clickPatternOption("pasteClickPattern");
	REQUIRE(app.waitUntil([&refusalText, &copiedNothing] { return refusalText() != copiedNothing; }));
	INFO(refusalText());
	CHECK(test::translated(refusalText()));

	// A pattern of a 3/4 event into the 5/8 event: the reason names the signature, which stays as it is.
	row.setSelection({1});
	lane.clickPatternOption("copyClickPattern");
	row.setSelection({2});
	lane.clickPatternOption("pasteClickPattern");
	REQUIRE(app.waitUntil([&refusalText] { return refusalText().find("3/4") != Rml::String::npos; }));
	INFO(refusalText());
	CHECK(test::translated(refusalText()));

	// The plus signs that Show Click Patterns adds carry the tooltip the table has.
	lane.clickPatternOption("showClickPatterns");
	const auto plusSigns = [&row]
	{
		Rml::ElementList found;
		row.element()->QuerySelectorAll(found, ".click-pattern-open");
		return found;
	};
	REQUIRE(app.waitUntil([&plusSigns] { return plusSigns().size() == 3; }));
	for (const Rml::Element* plus : plusSigns())
	{
		const Rml::String title = plus->GetAttribute<Rml::String>("title", "");
		INFO(title);
		CHECK(test::translated(title));
	}
}

TEST_CASE("Show Click Patterns shows the events' click patterns, and their plus signs open them in the editor", "[ui]")
{
	// Reference manual pp. 163, 322: Show Click Patterns in Signature Track Options shows each time signature event's
	// click pattern; a double click on an event's plus sign opens the Click Pattern Editor on its own pattern.
	test::UiApp app{{1000, 600}};
	const ui::EventDisplay& display = app.appUi().showProject();
	const Json track = app.call("track.add", {{"type", "signature"}}).at("track").at("id");
	Json own = change(1, 3, 4);
	own["clickPattern"] = {1, 0, 3};
	app.call("signature.add", own);
	app.call("signature.add", change(2, 3, 4));
	app.call("metronome.setPattern", {{"numerator", 3}, {"denominator", 4}, {"accents", {1, 3, 3}}});
	ui::SignatureLane& lane = *app.appUi().signatureLane();
	ui::SignatureRow& row = lane.row();
	REQUIRE(app.waitUntil([&row] { return row.time().signatures.changes().size() == 3; }));
	const auto found = [&row](Rml::Element* in, const std::string& selector)
	{
		Rml::ElementList elements;
		(in != nullptr ? in : row.element())->QuerySelectorAll(elements, selector);
		return elements;
	};
	const auto event = [&found](size_t index) { return found(nullptr, ".signature-event").at(index); };
	// The classes of an event's clicks.
	const auto clicks = [&found, &event](size_t index)
	{
		std::vector<std::string> classes;
		for (const Rml::Element* click : found(event(index), ".click"))
			classes.push_back(click->GetClassNames());
		return classes;
	};
	Rml::ElementDocument& document = *display.eventArea().GetOwnerDocument();
	const auto optionText = [&document]
	{
		auto* list =
			dynamic_cast<Rml::ElementFormControlSelect*>(document.QuerySelector("select[control=signatureOptions]"));
		for (int i = 0; list != nullptr && i < list->GetNumOptions(); ++i)
			if (list->GetOption(i)->GetAttribute<Rml::String>("value", "") == "showClickPatterns")
				return list->GetOption(i)->GetInnerRML();
		return Rml::String();
	};
	REQUIRE(app.waitUntil([&optionText] { return optionText() == "Show Click Patterns"; }));
	CHECK(found(nullptr, ".click-pattern").empty());

	// Shown: the event's own pattern, else the project's for its signature, else the default one, as wide as the bar.
	lane.clickPatternOption("showClickPatterns");
	REQUIRE(app.waitUntil([&found] { return found(nullptr, ".click-pattern").size() == 3; }));
	CHECK(
		clicks(0) == std::vector<std::string>{"click accent-1", "click accent-2", "click accent-2", "click accent-2"});
	CHECK(clicks(1) == std::vector<std::string>{"click accent-1", "click accent-0", "click accent-3"});
	CHECK(clicks(2) == std::vector<std::string>{"click accent-1", "click accent-3", "click accent-3"});
	REQUIRE(app.waitUntil([&optionText] { return optionText() == "Hide Click Patterns"; }));
	app.shell().step(milliseconds(0));
	const float ratio = document.GetContext()->GetDensityIndependentPixelRatio();
	CHECK(found(event(1), ".click-pattern").at(0)->GetOffsetWidth() / ratio ==
		Approx(1.5 / display.view().scale).margin(1.0)); // 3/4 at 120 BPM

	// A double click on the plus sign of the event without a pattern of its own opens it; an edit gives it one, in
	// one undo step, and the project's pattern for 3/4 stays.
	const size_t steps = app.call("history.get").at("steps").size();
	app.ui().click(std::nullopt, centre(*found(event(2), ".click-pattern-open").at(0)), ui::MouseButton::Left, 2, {});
	REQUIRE(app.waitUntil(
		[&app] { return !app.ui().dom(std::nullopt, "#click-pattern-editor", 0).at("elements").empty(); }));
	CHECK(app.ui().dom(std::nullopt, "#click-pattern-heading", 0).at("elements").at(0).value("text", "") ==
		"Click Pattern Editor: 3/4, bar 3");
	app.ui().click(std::nullopt, {"#click-pattern-beat-2-1", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app]
		{ return app.call("project.get").at("signatures").at(2).value("clickPattern", Json()) == Json{1, 1, 3}; }));
	CHECK(app.call("history.get").at("steps").size() == steps + 1);
	CHECK(app.call("metronome.get").at("patterns").at(0).at("accents") == Json{1, 3, 3});
	REQUIRE(app.waitUntil([&clicks]
		{ return clicks(2) == std::vector<std::string>{"click accent-1", "click accent-1", "click accent-3"}; }));
	const auto ownPattern = [&app]
	{ return app.call("project.get").at("signatures").at(2).value("clickPattern", Json()); };
	const auto checked = [&app](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements").at(0).at("attributes").contains("checked"); };

	// While the signature track is locked, the engine refuses an edit: the editor says why, and it and the event keep
	// the pattern.
	app.call("track.set", {{"track", track}, {"lock", true}});
	// Time for the lane to read the locked project, so that only the refusal can put the pattern back.
	app.waitUntil([] { return false; }, milliseconds(300));
	app.ui().click(std::nullopt, {"#click-pattern-beat-3-1", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&app]
		{
			return app.ui()
					   .dom(std::nullopt, "#click-pattern-error", 0)
					   .at("elements")
					   .at(0)
					   .value("text", "")
					   .find("locked") != std::string::npos;
		}));
	REQUIRE(app.waitUntil([&checked] { return checked("#click-pattern-beat-3-3"); }));
	CHECK_FALSE(checked("#click-pattern-beat-3-1"));
	CHECK(ownPattern() == Json{1, 1, 3});

	// Unlocked, an edit and its undo: the editor follows the undo.
	app.call("track.set", {{"track", track}, {"lock", false}});
	app.ui().click(std::nullopt, {"#click-pattern-beat-3-1", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&ownPattern] { return ownPattern() == Json{1, 1, 1}; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&ownPattern] { return ownPattern() == Json{1, 1, 3}; }));
	REQUIRE(app.waitUntil([&checked] { return checked("#click-pattern-beat-3-3"); }));
	CHECK_FALSE(checked("#click-pattern-beat-3-1"));

	// It closes when its event goes; hidden again, the patterns go.
	app.call("signature.remove", {{"bars", {2}}});
	REQUIRE(app.waitUntil(
		[&app] { return app.ui().dom(std::nullopt, "#click-pattern-editor", 0).at("elements").empty(); }));
	lane.clickPatternOption("showClickPatterns");
	REQUIRE(app.waitUntil([&found] { return found(nullptr, ".click-pattern").empty(); }));
}

TEST_CASE(
	"the signature track's inspector and the info line open the Click Pattern Editor on a time signature event", "[ui]")
{
	// Reference manual pp. 163, 183, 321: the signature track's Inspector lists its events with the click pattern they
	// use, and the info line shows the selected event's. A double click on a pattern there opens the Click Pattern
	// Editor on that event's own pattern, one undo step per edit, as the plus signs on the lane do.
	test::UiApp app{{1200, 700}};
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.appUi().docking().setVisible("project", "infoLine", true);
	app.appUi().docking().open("inspector");
	app.shell().step(milliseconds(0));
	const uint64_t track = app.call("track.add", {{"type", "signature"}}).at("track").at("id").get<uint64_t>();
	Json own = change(1, 3, 4);
	own["clickPattern"] = {1, 0, 3};
	app.call("signature.add", own);
	app.call("signature.add", change(2, 3, 4));
	app.call("metronome.setPattern", {{"numerator", 3}, {"denominator", 4}, {"accents", {1, 3, 3}}});
	ui::SignatureLane& lane = *app.appUi().signatureLane();
	REQUIRE(app.waitUntil([&lane] { return lane.row().time().signatures.changes().size() == 3; }));
	const auto elements = [&app](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements"); };
	const auto text = [&app](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements").at(0).value("text", ""); };

	// The signature track's Inspector lists every time signature event with the pattern it clicks: its own, the
	// project's for its signature, else the default one.
	app.appUi().trackList()->select({track});
	REQUIRE(app.waitUntil(
		[&elements] { return elements(".inspector [section=signature] .signature-event-row").size() == 3; }));
	CHECK(text(".inspector .signature-event-row[signature-bar=\"0\"] .signature-event-name") == "4/4");
	CHECK(text(".inspector .signature-event-row[signature-bar=\"0\"] .signature-event-pattern") == "1 2 2 2");
	CHECK(text(".inspector .signature-event-row[signature-bar=\"1\"] .signature-event-pattern") == "1 - 3");
	CHECK(text(".inspector .signature-event-row[signature-bar=\"2\"] .signature-event-pattern") == "1 3 3");

	// A double click on an event's pattern opens the editor on that event, whose edit gives it a pattern of its own in
	// one undo step.
	const size_t steps = app.call("history.get").at("steps").size();
	app.ui().click(std::nullopt,
		{".inspector .signature-event-row[signature-bar=\"1\"] .signature-event-pattern", 0, std::nullopt},
		ui::MouseButton::Left, 2, {});
	REQUIRE(app.waitUntil(
		[&app] { return !app.ui().dom(std::nullopt, "#click-pattern-editor", 0).at("elements").empty(); }));
	CHECK(app.ui().dom(std::nullopt, "#click-pattern-heading", 0).at("elements").at(0).value("text", "") ==
		"Click Pattern Editor: 3/4, bar 2");
	app.ui().click(std::nullopt, {"#click-pattern-beat-2-2", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app]
		{ return app.call("project.get").at("signatures").at(1).value("clickPattern", Json()) == Json{1, 2, 3}; }));
	CHECK(app.call("history.get").at("steps").size() == steps + 1);
	CHECK(app.call("metronome.get").at("patterns").at(0).at("accents") == Json{1, 3, 3});
	REQUIRE(app.waitUntil([&text]
		{ return text(".inspector .signature-event-row[signature-bar=\"1\"] .signature-event-pattern") == "1 2 3"; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&text]
		{ return text(".inspector .signature-event-row[signature-bar=\"1\"] .signature-event-pattern") == "1 - 3"; }));
	app.ui().click(std::nullopt, {"#click-pattern-close", 0, std::nullopt}, ui::MouseButton::Left, 1, {});

	// The info line shows the selected time signature event's signature and pattern; a click on the pattern opens the
	// editor on that event, whose edit is one undo step too.
	lane.row().setSelection({1});
	app.shell().step(milliseconds(0));
	REQUIRE(app.waitUntil(
		[&app]
		{
			return !app.ui()
						.dom(std::nullopt, "#info-line", 0)
						.at("elements")
						.at(0)
						.value("classes", Json::array())
						.empty();
		}));
	REQUIRE(app.waitUntil(
		[&elements]
		{
			return elements("#info-line [info-field=clickPattern].unavailable").empty() &&
				elements("#info-line [info-field=clickPattern]").size() == 1;
		}));
	CHECK(elements("#info-line [info-field=clickPattern].hidden").empty());
	CHECK(text("#info-line textdisplay[field=name]") == "3/4");
	CHECK(text("#info-line button[field=clickPattern]") == "1 - 3");
	const int64_t infoPosition = app.call("history.get").at("position").get<int64_t>();
	app.ui().click(
		std::nullopt, {"#info-line button[field=clickPattern]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&app] { return !app.ui().dom(std::nullopt, "#click-pattern-editor", 0).at("elements").empty(); }));
	CHECK(app.ui().dom(std::nullopt, "#click-pattern-heading", 0).at("elements").at(0).value("text", "") ==
		"Click Pattern Editor: 3/4, bar 2");
	app.ui().click(std::nullopt, {"#click-pattern-beat-1-4", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app]
		{ return app.call("project.get").at("signatures").at(1).value("clickPattern", Json()) == Json{4, 0, 3}; }));
	CHECK(app.call("history.get").at("position").get<int64_t>() == infoPosition + 1);
	REQUIRE(app.waitUntil([&text] { return text("#info-line button[field=clickPattern]") == "4 - 3"; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&text] { return text("#info-line button[field=clickPattern]") == "1 - 3"; }));

	// An event without a pattern of its own shows the project's, and an edit gives it one of its own.
	lane.row().setSelection({2});
	REQUIRE(app.waitUntil([&text] { return text("#info-line button[field=clickPattern]") == "1 3 3"; }));
	app.ui().click(
		std::nullopt, {"#info-line button[field=clickPattern]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&app] { return !app.ui().dom(std::nullopt, "#click-pattern-editor", 0).at("elements").empty(); }));
	CHECK(app.ui().dom(std::nullopt, "#click-pattern-heading", 0).at("elements").at(0).value("text", "") ==
		"Click Pattern Editor: 3/4, bar 3");
	app.ui().click(std::nullopt, {"#click-pattern-beat-3-1", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app]
		{ return app.call("project.get").at("signatures").at(2).value("clickPattern", Json()) == Json{1, 3, 1}; }));
	CHECK(app.call("metronome.get").at("patterns").at(0).at("accents") == Json{1, 3, 3});

	// Deselecting the event gives the info line back to its empty state and closes the editor.
	lane.row().setSelection({});
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json line = app.ui().dom(std::nullopt, "#info-line", 0).at("elements").at(0);
			const Json classes = line.value("classes", Json::array());
			return std::find(classes.begin(), classes.end(), "empty") != classes.end();
		}));
	REQUIRE(app.waitUntil(
		[&app] { return app.ui().dom(std::nullopt, "#click-pattern-editor", 0).at("elements").empty(); }));
}

TEST_CASE("the signature track's inspector edits time signature events' bars and signatures", "[ui]")
{
	// Reference manual pp. 183-184: the Signature Track Inspector lists each time signature event's bar and
	// signature. A double click on a bar changes the event's position (the first event stays at bar 1), and a double
	// click on the signature changes the time signature. Each is one undo step, keeps the event's click pattern, and
	// a refused or invalid edit shows the event's values again.
	test::UiApp app{{1200, 700}};
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	app.appUi().docking().open("inspector");
	app.shell().step(milliseconds(0));
	const uint64_t track = app.call("track.add", {{"type", "signature"}}).at("track").at("id").get<uint64_t>();
	Json patterned = change(2, 5, 8);
	patterned["clickPattern"] = {1, 0, 3};
	app.call("signature.add", patterned);
	app.call("signature.add", change(4, 3, 4));
	app.appUi().trackList()->select({track});
	const auto elements = [&app](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements"); };
	const auto text = [&app](const std::string& selector)
	{ return app.ui().dom(std::nullopt, selector, 0).at("elements").at(0).value("text", ""); };
	const auto hasAttribute = [&app](const std::string& selector, const std::string& name)
	{
		const Json attributes =
			app.ui().dom(std::nullopt, selector, 0).at("elements").at(0).value("attributes", Json::object());
		return attributes.contains(name);
	};
	const auto signatures = [&app] { return app.call("project.get").at("signatures"); };
	const auto field = [](int64_t bar, const std::string& name)
	{
		return ".inspector .signature-event-row[signature-bar=\"" + std::to_string(bar) + "\"] .signature-event-" +
			name;
	};
	const auto type = [&app](const std::string& selector, const std::string& typed)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
		app.shell().step(milliseconds(0));
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, typed);
		app.ui().key(std::nullopt, "Enter");
		app.shell().step(milliseconds(0));
	};
	REQUIRE(app.waitUntil(
		[&elements] { return elements(".inspector [section=signature] .signature-event-row").size() == 3; }));
	// The rows show the bar numbers from 1 and the events' signatures.
	CHECK(text(field(0, "bar")) == "1");
	CHECK(text(field(2, "bar")) == "3");
	CHECK(text(field(0, "name")) == "4/4");
	CHECK(text(field(2, "name")) == "5/8");
	// The first signature event always stays at bar 1.
	CHECK(hasAttribute(field(0, "bar"), "disabled"));
	CHECK(!hasAttribute(field(2, "bar"), "disabled"));

	// Editing a signature changes it in one undo step and keeps the event's click pattern.
	int64_t position = app.call("history.get").at("position").get<int64_t>();
	type(field(2, "name"), "7/16");
	REQUIRE(app.waitUntil(
		[&signatures]
		{
			const Json event = signatures().at(1);
			return event.value("numerator", 0) == 7 && event.value("denominator", 0) == 16;
		}));
	CHECK(app.call("history.get").at("position").get<int64_t>() == position + 1);
	CHECK(signatures().at(1).value("clickPattern", Json()) == Json{1, 0, 3});
	REQUIRE(app.waitUntil([&text, &field] { return text(field(2, "name")) == "7/16"; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&signatures] { return signatures().at(1).value("denominator", 0) == 8; }));
	REQUIRE(app.waitUntil([&text, &field] { return text(field(2, "name")) == "5/8"; }));

	// The first event's signature changes too, while its bar stays 1.
	position = app.call("history.get").at("position").get<int64_t>();
	type(field(0, "name"), "6/8");
	REQUIRE(app.waitUntil([&signatures] { return signatures().at(0).value("numerator", 0) == 6; }));
	CHECK(signatures().at(0).value("bar", int64_t{0}) == 0);
	CHECK(app.call("history.get").at("position").get<int64_t>() == position + 1);
	REQUIRE(app.waitUntil([&text, &field] { return text(field(0, "name")) == "6/8"; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&signatures] { return signatures().at(0).value("numerator", 0) == 4; }));
	REQUIRE(app.waitUntil([&text, &field] { return text(field(0, "name")) == "4/4"; }));

	// Editing the bar moves the event, keeping its signature and click pattern, in one undo step.
	position = app.call("history.get").at("position").get<int64_t>();
	type(field(2, "bar"), "6");
	REQUIRE(app.waitUntil(
		[&signatures]
		{
			const Json all = signatures();
			return std::any_of(all.begin(), all.end(), [](const Json& event)
				{ return event.value("bar", int64_t{0}) == 5 && event.value("numerator", 0) == 5; });
		}));
	CHECK(app.call("history.get").at("position").get<int64_t>() == position + 1);
	for (const Json& event : signatures())
		if (event.value("bar", int64_t{0}) == 5)
			CHECK(event.value("clickPattern", Json()) == Json{1, 0, 3});
	REQUIRE(app.waitUntil([&elements, &field] { return !elements(field(5, "bar")).empty(); }));
	CHECK(text(field(5, "bar")) == "6");
	CHECK(text(field(5, "name")) == "5/8");
	app.call("history.undo");
	REQUIRE(app.waitUntil([&elements, &field] { return !elements(field(2, "bar")).empty(); }));
	CHECK(text(field(2, "bar")) == "3");

	// Invalid text, the bar of another event and edits while the signature track is locked keep the event's values
	// and add no undo step.
	position = app.call("history.get").at("position").get<int64_t>();
	type(field(2, "bar"), "x");
	CHECK(signatures().at(1).value("bar", int64_t{0}) == 2);
	CHECK(app.call("history.get").at("position").get<int64_t>() == position);
	CHECK(text(field(2, "bar")) == "3");
	type(field(2, "bar"), "0");
	CHECK(signatures().at(1).value("bar", int64_t{0}) == 2);
	CHECK(app.call("history.get").at("position").get<int64_t>() == position);
	CHECK(text(field(2, "bar")) == "3");
	type(field(2, "bar"), "5");
	CHECK(signatures().at(1).value("bar", int64_t{0}) == 2);
	CHECK(app.call("history.get").at("position").get<int64_t>() == position);
	CHECK(text(field(2, "bar")) == "3");
	type(field(2, "name"), "x");
	CHECK(signatures().at(1).value("numerator", 0) == 5);
	CHECK(app.call("history.get").at("position").get<int64_t>() == position);
	CHECK(text(field(2, "name")) == "5/8");
	type(field(2, "name"), "4/5");
	CHECK(signatures().at(1).value("denominator", 0) == 8);
	CHECK(app.call("history.get").at("position").get<int64_t>() == position);
	CHECK(text(field(2, "name")) == "5/8");
	app.call("track.set", {{"track", track}, {"lock", true}});
	position = app.call("history.get").at("position").get<int64_t>();
	type(field(2, "bar"), "8");
	CHECK(signatures().at(1).value("bar", int64_t{0}) == 2);
	CHECK(app.call("history.get").at("position").get<int64_t>() == position);
	REQUIRE(app.waitUntil([&text, &field] { return text(field(2, "bar")) == "3"; }));
	type(field(2, "name"), "2/4");
	CHECK(signatures().at(1).value("numerator", 0) == 5);
	CHECK(app.call("history.get").at("position").get<int64_t>() == position);
	REQUIRE(app.waitUntil([&text, &field] { return text(field(2, "name")) == "5/8"; }));
	app.call("track.set", {{"track", track}, {"lock", false}});
}
