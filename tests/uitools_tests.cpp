// SPDX-License-Identifier: GPL-3.0-or-later
// The MCP UI tools (#58) on the fake shell, used the way an MCP client uses them: JSON-RPC requests as text on a server
// thread while the UI thread steps the shell. They read the DOM, take screenshots and inject input through
// ui::Automation; tests/window_tests.cpp checks screenshots and input on the GPU renderer.
#include "app/uitools.h"
#include "engine/engine.h"
#include "mcp/server.h"
#include "testutils/fakeui.h"
#include "testutils/schemaguards.h"
#include "testutils/slowframe.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/fonts.h"
#include "ui/keycommands.h"
#include "ui/renderer.h"
#include "ui/rmlui.h"
#include "ui/shell.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/Input.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;
using engine::Json;
using std::chrono::milliseconds;

namespace
{
	std::string document(const char* name)
	{
		return std::string(GNUBASE_TEST_DATA_DIR) + "/ui/" + name;
	}

	// Opens the rename dialog as a modal document when the button is clicked, as an app's button would.
	struct DialogOpener final : Rml::EventListener
	{
		void ProcessEvent(Rml::Event& event) override
		{
			Rml::ElementDocument* dialog =
				event.GetCurrentElement()->GetContext()->LoadDocument(document("automation-dialog.rml"));
			REQUIRE(dialog != nullptr);
			dialog->Show(Rml::ModalFlag::Modal);
		}
	};

	// Remembers the last event of each type and its parameters. Tests declare it before their Fixture, whose elements
	// let go of it when they go.
	struct Recorder final : Rml::EventListener
	{
		void ProcessEvent(Rml::Event& event) override
		{
			const std::string& type = event.GetType();
			Json parameters = {{"target", event.GetTargetElement()->GetId()}};
			for (const auto& [name, value] : event.GetParameters())
				parameters[name] = value.Get<Rml::String>();
			events[type] = parameters;
		}

		Json events = Json::object();
	};

	// The element with the id in a DOM tree that ui_dom returned; null if none.
	const Json* findId(const Json& nodes, const std::string& id)
	{
		for (const Json& node : nodes)
		{
			if (node.value("id", std::string()) == id)
				return &node;
			if (const auto children = node.find("children"); children != node.end())
				if (const Json* found = findId(*children, id))
					return found;
		}
		return nullptr;
	}

	// A 1920x1080 monitor, and a Retina monitor with twice the pixels per point to its right.
	std::vector<ui::Display> displays()
	{
		return {{1, "Primary", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, 1.0F},
			{2, "Retina", {1920, 0, 1440, 900}, {1920, 0, 1440, 900}, 2.0F}};
	}

	// The fake shell with a 640x480 window that shows automation.rml, and an MCP server with the UI tools. Tool calls
	// run on a thread of their own, as on the HTTP server, while this thread steps the shell like the app's UI thread.
	struct Fixture
	{
		Fixture()
		{
			ui::Fonts(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "fonts").load();
			window = open({100, 100, 640, 480}, "automation.rml");
			main = window->context().GetDocument(0);
			main->GetElementById("open")->AddEventListener(Rml::EventId::Click, &opener);
			app::addUiTools(server, ui.shell);
		}

		ui::Window* open(const ui::Rect& bounds, const char* name)
		{
			ui::WindowSpec spec;
			spec.bounds = bounds;
			ui::Window& opened = ui.shell.open(spec);
			Rml::ElementDocument* loaded = opened.context().LoadDocument(document(name));
			REQUIRE(loaded != nullptr);
			loaded->Show();
			ui.shell.step(milliseconds(0));
			return &opened;
		}

		// Sends the request on another thread and steps the shell until the answer is there.
		Json send(const std::string& tool, const Json& arguments)
		{
			const std::string request = Json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
				{"params", {{"name", tool}, {"arguments", arguments}}}}
											.dump();
			std::future<std::optional<std::string>> answer =
				std::async(std::launch::async, [this, request] { return server.handle(std::string_view(request)); });
			while (answer.wait_for(milliseconds(1)) != std::future_status::ready)
				ui.shell.step(milliseconds(0));
			const std::optional<std::string> text = answer.get();
			REQUIRE(text.has_value());
			const Json response = Json::parse(text.value_or("{}"));
			REQUIRE(response.contains("result"));
			return response.at("result");
		}

		// Calls a tool that must succeed; returns its structured result.
		Json call(const std::string& tool, const Json& arguments = Json::object())
		{
			const Json result = send(tool, arguments);
			INFO(result.dump());
			REQUIRE(!result.at("isError").get<bool>());
			return result.value("structuredContent", Json());
		}

		// Calls a tool that must fail; returns its error message.
		std::string fail(const std::string& tool, const Json& arguments)
		{
			const Json result = send(tool, arguments);
			INFO(result.dump());
			REQUIRE(result.at("isError").get<bool>());
			return result.at("content").at(0).at("text").get<std::string>();
		}

		// The size of the PNG that ui_screenshot returned.
		ui::Size screenshot(const Json& arguments)
		{
			const Json result = send("ui_screenshot", arguments);
			INFO(result.dump().substr(0, 500));
			REQUIRE(!result.at("isError").get<bool>());
			const Json& image = result.at("content").at(0);
			CHECK(image.at("type") == "image");
			CHECK(image.at("mimeType") == "image/png");
			const std::optional<ui::Image> png = ui::decodePng(test::fromBase64(image.at("data").get<std::string>()));
			REQUIRE(png.has_value());
			return {png.value_or(ui::Image{}).width, png.value_or(ui::Image{}).height};
		}

		DialogOpener opener; // before the UI, whose elements let go of it when they go
		test::FakeUi ui{displays()};
		engine::Engine engine;
		mcp::Server server{engine};
		ui::Window* window = nullptr;
		Rml::ElementDocument* main = nullptr;
	};
}

TEST_CASE("the UI tools are listed, those that only read marked read-only", "[unit]")
{
	Fixture fixture;
	const Json tools = fixture.server.handle(Json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/list"}})
						   .value_or(Json())
						   .at("result")
						   .at("tools");
	Json readOnly = Json::object();
	std::vector<std::string> unbounded;
	std::vector<std::string> unchecked;
	int patterns = 0;
	for (const Json& tool : tools)
	{
		const auto name = tool.at("name").get<std::string>();
		test::countPatterns(tool.at("inputSchema"), patterns, unbounded, name);
		test::uncheckedKeywords(tool.at("inputSchema"), unchecked, name);
		readOnly[tool.at("name").get<std::string>()] = tool.at("annotations").at("readOnlyHint");
	}
	CHECK(unbounded.empty());
	CHECK(unchecked.empty());
	for (const char* name : {"ui_windows", "ui_dom", "ui_accessibility", "ui_screenshot", "ui_wait"})
		CHECK(readOnly.value(name, false));
	for (const char* name : {"ui_move", "ui_click", "ui_drag", "ui_drop", "ui_wheel", "ui_key", "ui_text", "ui_close",
			 "ui_window", "ui_frames", "ui_menu_bar", "ui_file_dialog", "ui_accessibility_action"})
		CHECK(readOnly.value(name, true) == false);
}

TEST_CASE("ui_windows lists the windows with their pixel size, dp ratio and documents", "[unit]")
{
	Fixture fixture;
	const ui::Window* retina = fixture.open({2000, 100, 400, 300}, "boxes.rml");

	const Json windows = fixture.call("ui_windows").at("windows");
	REQUIRE(windows.size() == 2);
	CHECK(windows[0].at("id") == fixture.window->id());
	CHECK(windows[0].at("main") == true);
	CHECK(windows[0].at("width") == 640);
	CHECK(windows[0].at("height") == 480);
	CHECK(windows[0].at("dpRatio") == 1.0);
	CHECK(windows[0].at("documents") ==
		Json::parse(R"([{"title": "Automation", "source": ")" + document("automation.rml") +
			R"(", "visible": true, "modal": false}])"));
	CHECK(windows[1].at("id") == retina->id());
	CHECK(windows[1].at("main") == false);
	CHECK(windows[1].at("width") == 800);
	CHECK(windows[1].at("dpRatio") == 2.0);
}

TEST_CASE("ui_frames counts the frames drawn and tells what they took", "[unit]")
{
	Fixture fixture;
	const Json before = fixture.call("ui_frames", {{"clear", true}});
	CHECK(before.at("count").get<int>() > 0);
	CHECK(fixture.call("ui_frames").at("count") == 0);
	for (int i = 0; i < 3; ++i)
	{
		ui::Shell& shell = fixture.ui.shell;
		shell.requestRender();
		shell.step(milliseconds(0));
	}
	const Json frames = fixture.call("ui_frames");
	CHECK(frames.at("count") == 3);
	for (const char* part : {"period", "frame", "input", "tasks", "update", "draw"})
	{
		CAPTURE(part);
		CHECK(frames.at(part).at("median").get<double>() <= frames.at(part).at("p95").get<double>());
		CHECK(frames.at(part).at("p95").get<double>() <= frames.at(part).at("max").get<double>());
	}
	CHECK(frames.at("frame").at("max").get<double>() >= frames.at("draw").at("max").get<double>());
}

TEST_CASE("ui_dom reads the DOM: ids, classes, attributes, text, values, visibility and boxes in pixels", "[unit]")
{
	Fixture fixture;
	const Json tree = fixture.call("ui_dom").at("elements");
	REQUIRE(tree.size() == 1); // the window's one document
	CHECK(tree[0].at("tag") == "body");
	const Json* button = findId(tree, "open");
	REQUIRE(button != nullptr);
	CHECK(button->at("tag") == "button");
	CHECK(button->at("classes") == Json::array({"primary", "wide"}));
	CHECK(button->at("attributes") == Json{{"title", "Opens the rename dialog"}});
	CHECK(button->at("box") == Json{{"x", 10}, {"y", 10}, {"width", 120}, {"height", 30}});
	CHECK(button->at("visible") == true);
	CHECK(button->at("children") == Json::array({Json{{"text", "Rename track"}}}));
	const Json* search = findId(tree, "search");
	REQUIRE(search != nullptr);
	CHECK(search->at("value") == "");
	const Json* hidden = findId(tree, "hidden");
	REQUIRE(hidden != nullptr);
	CHECK(hidden->at("visible") == false);

	SECTION("a selector picks elements; depth limits their children, and elements without them have their text")
	{
		const Json items = fixture.call("ui_dom", {{"selector", "li.item"}, {"depth", 0}}).at("elements");
		REQUIRE(items.size() == 5);
		CHECK(items[1].at("text") == "Bass");
		CHECK(items[1].at("classes") == Json::array({"item", "selected"}));
		CHECK(!items[1].contains("children"));
		const Json list = fixture.call("ui_dom", {{"selector", "#items"}, {"depth", 1}}).at("elements");
		REQUIRE(list.size() == 1);
		CHECK(list[0].at("children").size() == 5);
		CHECK(list[0].at("children")[0].at("text") == "Drums");
		CHECK(fixture.call("ui_dom", {{"selector", "#nothing"}}).at("elements").empty());
	}
	SECTION("a drop-down list has its options, which aren't DOM children, with their value and text")
	{
		const Json found = fixture.call("ui_dom", {{"selector", "#sound"}, {"depth", 0}}).at("elements");
		REQUIRE(found.size() == 1);
		CHECK(found[0].at("value") == "pad");
		CHECK(found[0].at("options") == Json::parse(R"([{"value": "piano", "text": "Grand piano", "selected": false},
				{"value": "pad", "text": "Warm pad", "selected": true, "userData": true}])"));
	}
	SECTION("boxes are in the window's pixels, twice the dp on a Retina monitor")
	{
		const ui::Window* retina = fixture.open({2000, 100, 640, 480}, "automation.rml");
		const Json found = fixture.call("ui_dom", {{"window", retina->id()}, {"selector", "#open"}}).at("elements");
		REQUIRE(found.size() == 1);
		CHECK(found[0].at("box") == Json{{"x", 20}, {"y", 20}, {"width", 240}, {"height", 60}});
	}
}

TEST_CASE("an MCP client opens a dialog by clicking and reads its contents back", "[unit]")
{
	Fixture fixture;
	CHECK(fixture.call("ui_click", {{"selector", "#open"}}).at("element").at("id") == "open");
	const Json dialog = fixture.call("ui_wait", {{"selector", "#rename"}}).at("elements");
	REQUIRE(dialog.size() == 1);
	CHECK(dialog[0].at("visible") == true);
	const Json documents = fixture.call("ui_windows").at("windows")[0].at("documents");
	REQUIRE(documents.size() == 2);
	CHECK(documents[1].at("title") == "Rename track");
	CHECK(documents[1].at("modal") == true);

	const Json contents = fixture.call("ui_dom", {{"selector", "#rename"}}).at("elements");
	const Json* message = findId(contents, "message");
	REQUIRE(message != nullptr);
	CHECK(message->at("children") == Json::array({Json{{"text", "Enter a new name for Audio 01."}}}));
	const Json* name = findId(contents, "name");
	REQUIRE(name != nullptr);
	CHECK(name->at("value") == "Audio 01");

	// The dialog takes typing: select the name and type a new one.
	CHECK(fixture.call("ui_click", {{"selector", "#name"}}).at("element").at("id") == "name");
	fixture.call("ui_key", {{"keys", "Mod+A"}});
	CHECK(fixture.call("ui_text", {{"text", "Bass"}}).at("focus").at("id") == "name");
	CHECK(fixture.call("ui_dom", {{"selector", "#name"}}).at("elements")[0].at("value") == "Bass");
}

TEST_CASE("ui_text fails while the window's text input is off, as a user's typing never arrives then", "[unit]")
{
	Recorder recorder;
	Fixture fixture;
	fixture.main->AddEventListener(Rml::EventId::Textinput, &recorder, true);
	Rml::Element* search = fixture.main->GetElementById("search");

	SECTION("no element has the focus")
	{
		CHECK(fixture.fail("ui_text", {{"text", "drums"}}).find("text input is off") != std::string::npos);
	}
	SECTION("an element that is no text field has it")
	{
		REQUIRE(fixture.main->GetElementById("handle")->Focus());
		const std::string error = fixture.fail("ui_text", {{"text", "drums"}});
		CHECK(error.find("text input is off") != std::string::npos);
		CHECK(error.find("div#handle") != std::string::npos);
	}
	SECTION("the text field lost it")
	{
		search->Focus();
		search->Blur();
		CHECK(fixture.fail("ui_text", {{"text", "drums"}}).find("text input is off") != std::string::npos);
	}
	CHECK(!recorder.events.contains("textinput"));
	CHECK(fixture.call("ui_dom", {{"selector", "#search"}}).at("elements")[0].at("value").get<std::string>().empty());
}

TEST_CASE("ui_key presses keys with modifiers, and ui_text types into the focused field", "[unit]")
{
	Recorder recorder;
	Fixture fixture;
	fixture.main->AddEventListener(Rml::EventId::Keydown, &recorder, true); // text fields stop keys from bubbling
	fixture.call("ui_click", {{"selector", "#search"}});
	CHECK(fixture.call("ui_text", {{"text", "drums"}}).at("focus").at("id") == "search");
	CHECK(fixture.call("ui_dom", {{"selector", "#search"}}).at("elements")[0].at("value") == "drums");

	fixture.call("ui_key", {{"keys", "Ctrl+Shift+F5"}});
	const Json& pressed = recorder.events.at("keydown");
	CHECK(pressed.at("key_identifier") == std::to_string(Rml::Input::KI_F5));
	CHECK(pressed.at("ctrl_key") == "1");
	CHECK(pressed.at("shift_key") == "1");
	CHECK(pressed.at("alt_key") == "0");
	for (const char* keys : {"Enter", "Escape", "Tab", "Backspace", "Delete", "Home", "End", "PageUp", "PageDown", "Up",
			 "Down", "Left", "Right", "Space", "a", "Z", "0", "9", "F1", "F24", "Alt+Cmd+Q", "Meta+S"})
	{
		INFO(keys);
		fixture.call("ui_key", {{"keys", keys}});
	}
	CHECK_THAT(fixture.fail("ui_key", {{"keys", "Hyper+Q"}}), ContainsSubstring("Hyper"));
	CHECK_THAT(fixture.fail("ui_key", {{"keys", "Flux"}}), ContainsSubstring("Flux"));
}

TEST_CASE("ui_move hovers, ui_wheel scrolls and ui_drag drops one element on another", "[unit]")
{
	Recorder recorder;
	Fixture fixture;
	const Json hovered = fixture.call("ui_move", {{"selector", "#open"}}).at("element");
	CHECK(hovered.at("id") == "open");
	CHECK(hovered.at("pseudoClasses") == Json::array({"hover"}));
	CHECK(fixture.call("ui_move", {{"x", 300}, {"y", 130}}).at("element").at("id") == "target");

	fixture.main->AddEventListener(Rml::EventId::Mousescroll, &recorder);
	fixture.main->AddEventListener(Rml::EventId::Dragdrop, &recorder);
	CHECK(fixture.call("ui_wheel", {{"selector", "#items"}, {"dy", 2}}).at("element").at("tag") == "li");
	CHECK(std::stof(recorder.events.at("mousescroll").at("wheel_delta_y").get<std::string>()) == 2.0F);
	CHECK(std::stof(recorder.events.at("mousescroll").at("wheel_delta_x").get<std::string>()) == 0.0F);

	const Json dropped =
		fixture.call("ui_drag", {{"from", {{"selector", "#handle"}}}, {"to", {{"selector", "#target"}}}});
	CHECK(dropped.at("element").at("id") == "target");
	CHECK(recorder.events.at("dragdrop").at("target") == "target");

	// A drag moves the clock on by a second and leaves it there, also after more drags, so neither a click nor another
	// drag right after is a double click.
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true);
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	const double before = clock->GetElapsedTime();
	for (int i = 0; i < 2; ++i)
		fixture.call("ui_drag", {{"from", {{"selector", "#handle"}}}, {"to", {{"selector", "#target"}}}});
	// The earlier drag advanced the clock by one second before it was frozen, so the clock adds the advances to the
	// frozen time in one sum, while before + 2.0 regroups it; floating-point addition is not associative, and the
	// results can differ by one ULP depending on the sub-second time the clock froze at.
	CHECK_THAT(clock->GetElapsedTime(), WithinAbs(before + 2.0, 1e-9));
}

TEST_CASE(
	"UI tools scroll a target in a scrolled-away part of its container into view first, as a user would", "[unit]")
{
	Recorder recorder;
	Fixture fixture;
	Rml::Element* list = fixture.main->GetElementById("items");
	// Drums is in view: nothing scrolls.
	CHECK(fixture.call("ui_click", {{"selector", "li"}, {"index", 0}}).at("element").at("text") == "Drums");
	CHECK(list->GetScrollTop() == 0.0F);
	// Guitar is below the list's visible part: the list scrolls just so far that it is in view, and Guitar gets the
	// click, not what is below the list.
	CHECK(fixture.call("ui_click", {{"selector", "li"}, {"index", 4}}).at("element").at("text") == "Guitar");
	CHECK(list->GetScrollTop() == 40.0F);
	CHECK(fixture.call("ui_move", {{"selector", "li"}, {"index", 0}}).at("element").at("text") == "Drums");
	CHECK(list->GetScrollTop() == 0.0F);

	// A drag within the list onto an item scrolled away: the list scrolls, and the button goes down on Bass where it is
	// then, not on Keys, which took Bass's place.
	fixture.main->AddEventListener(Rml::EventId::Dragstart, &recorder);
	fixture.main->AddEventListener(Rml::EventId::Dragdrop, &recorder);
	CHECK(fixture.call("ui_drag", {{"from", {{"selector", "#bass"}}}, {"to", {{"selector", "#vocals"}}}})
			  .at("element")
			  .at("id") == "vocals");
	CHECK(list->GetScrollTop() == 20.0F);
	CHECK(recorder.events.at("dragstart").at("target") == "bass");
	CHECK(recorder.events.at("dragdrop").at("target") == "vocals");
	// Drums and Guitar can't both be in view: an error, and no input.
	recorder.events = Json::object();
	CHECK_THAT(fixture.fail("ui_drag", {{"from", {{"selector", "#drums"}}}, {"to", {{"selector", "#guitar"}}}}),
		ContainsSubstring("#drums and the other end of the drag can't both be in view"));
	CHECK(recorder.events.empty());
	CHECK(list->GetScrollTop() == 40.0F); // the attempt leaves the list scrolled to the end
}

TEST_CASE("ui_click rejects a target whose centre stays hidden after scrolling", "[unit]")
{
	Recorder recorder;
	Fixture fixture;
	const ui::Window* window = fixture.open({100, 100, 640, 480}, "automation-hidden-targets.rml");
	for (const Rml::EventId id :
		{Rml::EventId::Mousemove, Rml::EventId::Mousedown, Rml::EventId::Mouseup, Rml::EventId::Click})
		window->context().GetDocument(0)->AddEventListener(id, &recorder);

	for (const char* selector : {"#cut-off", "#tall", "#wide", "#below", "#beside", "#window-edge", "#clip-edge"})
	{
		CAPTURE(selector);
		CHECK_THAT(fixture.fail("ui_click", {{"window", window->id()}, {"selector", selector}}),
			ContainsSubstring(std::string(selector) + " has its centre hidden after scrolling"));
		CHECK(recorder.events.empty());
	}
}

// RmlUi's hit test gives a mouse pixel to the box that covers the pixel's centre, so the pixel past the window's
// or a clipping region's far edge is outside (#864): #window-edge and #clip-edge, whose centres are there, are hidden
// above. A box with edges on half pixels owns the one pixel whose centre is inside, which its rounded box missed.
TEST_CASE("ui_click aims at the pixel whose centre a box covers", "[unit]")
{
	Fixture fixture;
	const ui::Window* window = fixture.open({100, 100, 640, 480}, "automation-hidden-targets.rml");
	CHECK(fixture.call("ui_click", {{"window", window->id()}, {"selector", "#half-pixel"}}).at("element").at("id") ==
		"half-pixel");
}

TEST_CASE("ui_drag rejects a start that stays hidden without blaming the other end", "[unit]")
{
	Recorder recorder;
	Fixture fixture;
	const ui::Window* window = fixture.open({100, 100, 640, 480}, "automation-hidden-targets.rml");
	for (const Rml::EventId id : {Rml::EventId::Mousemove, Rml::EventId::Mousedown, Rml::EventId::Mouseup,
			 Rml::EventId::Dragstart, Rml::EventId::Dragdrop})
		window->context().GetDocument(0)->AddEventListener(id, &recorder);

	for (const char* selector : {"#cut-off", "#tall"})
	{
		CAPTURE(selector);
		const std::string message = fixture.fail(
			"ui_drag", {{"window", window->id()}, {"from", {{"selector", selector}}}, {"to", {{"x", 20}, {"y", 200}}}});
		CHECK_THAT(message, ContainsSubstring(std::string(selector) + " has its centre hidden after scrolling"));
		CHECK(message.find("other end") == std::string::npos);
		CHECK(recorder.events.empty());
	}
}

TEST_CASE("ui_click with action down holds the button across other tool calls until action up", "[unit]")
{
	Recorder recorder;
	Fixture fixture;
	for (const Rml::EventId id : {Rml::EventId::Mousedown, Rml::EventId::Mouseup, Rml::EventId::Dragstart,
			 Rml::EventId::Drag, Rml::EventId::Dragdrop})
		fixture.main->AddEventListener(id, &recorder);

	// Pressed on the handle, the button stays down while other tools run and the mouse moves: the handle is dragged,
	// with the keys each move holds, and dropped only when the button goes up, where the mouse is.
	CHECK(fixture.call("ui_click", {{"selector", "#handle"}, {"action", "down"}}).at("element").at("id") == "handle");
	CHECK(recorder.events.at("mousedown").at("target") == "handle");
	CHECK(recorder.events.at("mousedown").at("button") == "0");
	fixture.call("ui_move", {{"x", 300}, {"y", 60}, {"modifiers", Json::array({"shift"})}});
	CHECK(recorder.events.at("dragstart").at("target") == "handle");
	CHECK(recorder.events.at("drag").at("shift_key") == "1");
	fixture.call("ui_move", {{"selector", "#target"}});
	CHECK(recorder.events.at("drag").at("shift_key") == "0");
	fixture.call("ui_windows");
	CHECK(!recorder.events.contains("mouseup"));
	CHECK(!recorder.events.contains("dragdrop"));
	CHECK(fixture.call("ui_click", {{"action", "up"}}).at("element").at("id") == "target");
	CHECK(recorder.events.at("mouseup").at("target") == "target");
	CHECK(recorder.events.at("dragdrop").at("target") == "target");

	// Any button, at a point or an element, with modifiers.
	recorder.events = Json::object();
	fixture.call("ui_click",
		{{"x", 300}, {"y", 130}, {"button", "right"}, {"action", "down"}, {"modifiers", Json::array({"shift"})}});
	CHECK(recorder.events.at("mousedown").at("target") == "target");
	CHECK(recorder.events.at("mousedown").at("button") == "1");
	CHECK(recorder.events.at("mousedown").at("shift_key") == "1");
	CHECK(!recorder.events.contains("mouseup"));
	fixture.call("ui_click", {{"selector", "#handle"}, {"button", "right"}, {"action", "up"}});
	CHECK(recorder.events.at("mouseup").at("target") == "handle");
	CHECK(recorder.events.at("mouseup").at("button") == "1");
	CHECK(recorder.events.at("mouseup").at("shift_key") == "0");

	// A count is for clicks, and a point needs x and y.
	recorder.events = Json::object();
	CHECK_THAT(fixture.fail("ui_click", {{"selector", "#handle"}, {"action", "down"}, {"count", 2}}),
		ContainsSubstring("count"));
	CHECK_THAT(fixture.fail("ui_click", {{"x", 300}, {"action", "down"}}), ContainsSubstring("x and y go together"));
	CHECK_THAT(fixture.fail("ui_move", {{"y", 130}}), ContainsSubstring("x and y go together"));
	CHECK(!recorder.events.contains("mousedown"));
	// Half a point turns no wheel where the mouse is instead.
	fixture.main->AddEventListener(Rml::EventId::Mousescroll, &recorder);
	fixture.call("ui_move", {{"selector", "#items"}});
	CHECK_THAT(fixture.fail("ui_wheel", {{"x", 300}, {"dy", 1}}), ContainsSubstring("x and y go together"));
	CHECK(!recorder.events.contains("mousescroll"));
	fixture.call("ui_wheel", {{"dy", 1}}); // with no point at all, it does
	CHECK(recorder.events.contains("mousescroll"));
}

TEST_CASE("a button that ui_click holds in one window is listed and can't be used in another until it's let go there",
	"[unit]")
{
	Recorder recorder;
	Recorder otherRecorder;
	Fixture fixture;
	const ui::Window* other = fixture.open({2000, 100, 400, 300}, "automation.rml");
	Rml::ElementDocument* otherDocument = other->context().GetDocument(0);
	for (const Rml::EventId id :
		{Rml::EventId::Mousemove, Rml::EventId::Mousedown, Rml::EventId::Mouseup, Rml::EventId::Dragdrop})
	{
		fixture.main->AddEventListener(id, &recorder);
		otherDocument->AddEventListener(id, &otherRecorder);
	}
	const auto held = [&fixture](size_t window)
	{ return fixture.call("ui_windows").at("windows").at(window).at("heldButtons"); };
	CHECK(held(0) == Json::array());
	CHECK(held(1) == Json::array());

	// Pressed in the main window, the left button can be neither released, pressed, clicked nor dragged in the other
	// one, as the OS sends the release to the window that got the press. Nothing reaches the other window.
	fixture.call("ui_click", {{"selector", "#handle"}, {"action", "down"}});
	CHECK(held(0) == Json::array({"left"}));
	CHECK(held(1) == Json::array());
	const Json elsewhere = {{"window", other->id()}, {"selector", "#target"}};
	for (const char* action : {"up", "down", "click"})
	{
		Json arguments = elsewhere;
		arguments["action"] = action;
		CHECK_THAT(fixture.fail("ui_click", arguments),
			ContainsSubstring("left button is held in window " + std::to_string(fixture.window->id())));
	}
	CHECK_THAT(fixture.fail("ui_drag",
				   {{"window", other->id()}, {"from", {{"selector", "#handle"}}}, {"to", {{"selector", "#target"}}}}),
		ContainsSubstring("left button is held in window"));
	CHECK(otherRecorder.events.empty());

	// Other buttons are free there, and held on their own.
	fixture.call(
		"ui_click", {{"window", other->id()}, {"selector", "#target"}, {"button", "right"}, {"action", "down"}});
	CHECK(otherRecorder.events.at("mousedown").at("button") == "1");
	CHECK(held(0) == Json::array({"left"}));
	CHECK(held(1) == Json::array({"right"}));
	// An up without a window is for the main window.
	CHECK_THAT(fixture.fail("ui_click", {{"button", "right"}, {"action", "up"}}),
		ContainsSubstring("right button is held in window " + std::to_string(other->id())));
	fixture.call("ui_click", {{"window", other->id()}, {"button", "right"}, {"action", "up"}});
	CHECK(held(1) == Json::array());

	// Released where it was pressed, the drag ends there, and the button is free again in the other window.
	fixture.call("ui_move", {{"selector", "#target"}});
	fixture.call("ui_click", {{"action", "up"}});
	CHECK(recorder.events.at("dragdrop").at("target") == "target");
	CHECK(held(0) == Json::array());
	CHECK(fixture.call("ui_click", elsewhere).at("element").at("id") == "target");
	CHECK(otherRecorder.events.at("mouseup").at("button") == "0");
}

TEST_CASE("a button that ui_click holds is let go by a click there, a release outside the elements or its window's end",
	"[unit]")
{
	Fixture fixture;
	const ui::WindowId other = fixture.open({2000, 100, 400, 300}, "automation.rml")->id();
	const auto held = [&fixture](size_t window)
	{ return fixture.call("ui_windows").at("windows").at(window).at("heldButtons"); };
	const auto press = [&fixture](const char* button)
	{ fixture.call("ui_click", {{"selector", "#handle"}, {"button", button}, {"action", "down"}}); };

	// The user's own button going up in the window lets a forgotten one go too, as it ends the drag; another button's
	// doesn't.
	press("left");
	press("middle");
	CHECK(held(0) == Json::array({"left", "middle"}));
	ui::WindowEvent up{ui::WindowEventKind::Input, fixture.window->id()};
	up.buttonUp = 0;
	fixture.ui.windows.push(up);
	fixture.ui.shell.step(milliseconds(0));
	CHECK(held(0) == Json::array({"middle"}));
	fixture.call("ui_click", {{"button", "middle"}, {"action", "up"}});
	CHECK(held(0) == Json::array());

	// A click's and a drag's own release in the window, and a release, also over no element.
	press("left");
	fixture.call("ui_click", {{"x", -20}, {"y", -20}});
	CHECK(held(0) == Json::array());
	press("left");
	fixture.call("ui_drag", {{"from", {{"selector", "#handle"}}}, {"to", {{"x", -20}, {"y", -20}}}});
	CHECK(held(0) == Json::array());
	press("left");
	fixture.call("ui_click", {{"x", -20}, {"y", -20}, {"action", "up"}});
	CHECK(held(0) == Json::array());

	// A window that closes holds no button.
	fixture.call("ui_click", {{"window", other}, {"selector", "#handle"}, {"action", "down"}});
	CHECK(held(1) == Json::array({"left"}));
	fixture.ui.shell.close(other);
	fixture.call("ui_click", {{"selector", "#target"}});
}

TEST_CASE("ui_click with a count of 2 is a double click however long the frames between the presses take", "[unit]")
{
	Recorder recorder;
	Fixture fixture;
	fixture.main->AddEventListener(Rml::EventId::Dblclick, &recorder);
	// The first press's frame takes longer than RmlUi's double click time, as in a slow build on a busy machine.
	test::SlowFrame frame(*fixture.main);

	fixture.call("ui_click", {{"selector", "#target"}, {"count", 2}});
	CHECK(recorder.events.at("dblclick").at("target") == "target");

	// The clock runs on afterwards: two clicks that are that far apart are two clicks.
	recorder.events = Json::object();
	frame.again();
	fixture.call("ui_click", {{"selector", "#target"}});
	fixture.call("ui_click", {{"selector", "#target"}});
	CHECK(!recorder.events.contains("dblclick"));

	// A clock that a test froze stays frozen through a double click, which doesn't thaw it.
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->freeze(true);
	const std::shared_ptr<void> thaw(nullptr, [clock](void*) { clock->freeze(false); });
	clock->advance(1.0); // clear of the clicks before
	recorder.events = Json::object();
	fixture.call("ui_click", {{"selector", "#target"}, {"count", 2}});
	CHECK(recorder.events.at("dblclick").at("target") == "target");
	CHECK(clock->frozen());
}

TEST_CASE("ui_drop drops files on an element, as the window system does", "[unit]")
{
	Recorder recorder;
	Fixture fixture;
	fixture.main->AddEventListener(ui::g_fileDropEvent, &recorder);
	const Json dropped = fixture.call("ui_drop", {{"selector", "#target"}, {"files", {"a.wav", "b.mid"}}});
	CHECK(dropped.at("element").at("id") == "target");
	const Json& event = recorder.events.at(ui::g_fileDropEvent);
	CHECK(event.at("target") == "target");
	CHECK(event.at("files") == "a.wav\nb.mid");
	CHECK(event.at("count") == "2");
	CHECK(event.at("mouse_x") == "290"); // the centre of #target, 250 to 330 by 100 to 180
	CHECK(event.at("mouse_y") == "140");
	CHECK_THAT(
		fixture.fail("ui_drop", {{"selector", "#target"}, {"files", Json::array()}}), ContainsSubstring("needs files"));
}

TEST_CASE("ui_screenshot returns a PNG of a window or of one element", "[unit]")
{
	Fixture fixture;
	CHECK(fixture.screenshot(Json::object()) == ui::Size{640, 480});
	CHECK(fixture.screenshot({{"selector", "#open"}}) == ui::Size{120, 30});
	CHECK(fixture.screenshot({{"selector", "li"}, {"index", 1}}) == ui::Size{190, 20}); // beside the scroll bar
	const ui::Window* retina = fixture.open({2000, 100, 400, 300}, "automation.rml");
	CHECK(fixture.screenshot({{"window", retina->id()}}) == ui::Size{800, 600});
	CHECK(fixture.screenshot({{"window", retina->id()}, {"selector", "#open"}}) == ui::Size{240, 60});
	CHECK_THAT(fixture.fail("ui_screenshot", {{"selector", "#hidden"}}), ContainsSubstring("not visible"));
}

TEST_CASE("ui_wait waits until a condition holds, and fails when it doesn't in time", "[unit]")
{
	Fixture fixture;
	CHECK(fixture.call("ui_wait", {{"selector", "#hidden"}, {"visible", false}}).at("elements").size() == 1);
	CHECK(fixture.call("ui_wait", {{"selector", "#gone"}, {"visible", false}}).at("elements").empty());
	const Json vocals = fixture.call("ui_wait", {{"selector", "li"}, {"text", "Vocals"}}).at("elements");
	REQUIRE(vocals.size() == 1);
	CHECK(vocals[0].at("text") == "Vocals");
	CHECK_THAT(fixture.fail("ui_wait", {{"selector", "#never"}, {"seconds", 0.2}}), ContainsSubstring("#never"));

	// The dialog opens while the client waits for it.
	const std::string request = Json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
		{"params", {{"name", "ui_wait"}, {"arguments", {{"selector", "#rename"}, {"seconds", 10}}}}}}
									.dump();
	std::future<std::optional<std::string>> answer = std::async(
		std::launch::async, [&fixture, &request] { return fixture.server.handle(std::string_view(request)); });
	for (int i = 0; i < 20; ++i)
	{
		fixture.ui.shell.step(milliseconds(0));
		std::this_thread::sleep_for(milliseconds(5));
	}
	CHECK(answer.wait_for(milliseconds(0)) == std::future_status::timeout);
	fixture.window->context().LoadDocument(document("automation-dialog.rml"))->Show();
	while (answer.wait_for(milliseconds(1)) != std::future_status::ready)
		fixture.ui.shell.step(milliseconds(0));
	const Json result = Json::parse(answer.get().value_or("{}")).at("result");
	CHECK(result.at("isError") == false);
	CHECK(result.at("structuredContent").at("elements")[0].at("id") == "rename");
}

TEST_CASE("the UI tools say what they can't do: no such window, no match, an invisible element", "[unit]")
{
	Fixture fixture;
	CHECK_THAT(fixture.fail("ui_dom", {{"window", 99}}), ContainsSubstring("no window 99"));
	CHECK_THAT(fixture.fail("ui_click", {{"selector", "#missing"}}), ContainsSubstring("no element matches #missing"));
	CHECK_THAT(fixture.fail("ui_click", {{"selector", "li"}, {"index", 9}}), ContainsSubstring("5 elements match li"));
	CHECK_THAT(fixture.fail("ui_click", {{"selector", "#hidden"}}), ContainsSubstring("not visible"));
	CHECK_THAT(fixture.fail("ui_click", Json::object()), ContainsSubstring("selector or x and y"));
	CHECK_THAT(fixture.fail("ui_click", {{"selector", "#open"}, {"button", "fourth"}}), ContainsSubstring("button"));
}

TEST_CASE("a UI tool fails at once when the UI quits before running it", "[unit]")
{
	Fixture fixture;
	const int wakes = fixture.ui.windows.wakes();
	const std::string request =
		Json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"}, {"params", {{"name", "ui_windows"}}}}.dump();
	std::future<std::optional<std::string>> answer = std::async(
		std::launch::async, [&fixture, &request] { return fixture.server.handle(std::string_view(request)); });
	while (fixture.ui.windows.wakes() == wakes) // the tool posted its work
		std::this_thread::sleep_for(milliseconds(1));
	fixture.ui.shell.quit();
	REQUIRE(answer.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
	const Json result = Json::parse(answer.get().value_or("{}")).at("result");
	CHECK(result.at("isError") == true);
	CHECK_THAT(result.at("content")[0].at("text").get<std::string>(), ContainsSubstring("closed"));
}

TEST_CASE("ui_window activates, minimizes and restores a window, as the Windows dialog does", "[unit]")
{
	Fixture fixture;
	const ui::WindowId main = fixture.window->id();
	const ui::WindowId other = fixture.open({800, 100, 400, 300}, "boxes.rml")->id();
	fixture.call("ui_window", {{"window", other}, {"action", "minimize"}});
	CHECK(fixture.ui.windows.minimized(other));
	fixture.call("ui_window", {{"window", other}, {"action", "restore"}});
	CHECK(!fixture.ui.windows.minimized(other));
	fixture.call("ui_window", {{"window", other}, {"action", "minimize"}});
	fixture.call("ui_window", {{"window", main}, {"action", "activate"}});
	CHECK(fixture.ui.windows.front() == main);
	fixture.call("ui_window", {{"window", other}, {"action", "activate"}});
	CHECK(!fixture.ui.windows.minimized(other));
	CHECK(fixture.ui.windows.front() == other);
	// deactivate takes the keyboard focus away, as the window system reports it: every key of that window goes up
	// (#2143).
	std::vector<ui::WindowId> lost;
	fixture.ui.shell.onKeyReleased(
		[&lost](ui::Window& window, const ui::KeyPress& keys)
		{
			if (keys.focusLost)
				lost.push_back(window.id());
		});
	fixture.call("ui_window", {{"window", other}, {"action", "deactivate"}});
	CHECK(lost == std::vector<ui::WindowId>{other});
	fixture.ui.shell.onKeyReleased({});
	CHECK_THAT(fixture.fail("ui_window", {{"window", other}, {"action", "maximize"}}), ContainsSubstring("action"));
	CHECK_THAT(fixture.fail("ui_window", {{"window", 99}, {"action", "restore"}}), ContainsSubstring("no window 99"));
}

TEST_CASE("ui_close asks to close a window, or to quit, as the OS does, in the UI's next step", "[unit]")
{
	std::vector<ui::WindowId> closing;  // before the fixture, whose shell holds the handlers
	std::vector<ui::WindowId> quitting; // that record into them
	Fixture fixture;
	ui::Shell& shell = fixture.ui.shell;
	const ui::WindowId main = fixture.window->id();
	const ui::WindowId other = fixture.open({800, 100, 400, 300}, "boxes.rml")->id();
	shell.onCloseRequest([&closing](ui::Window& window) { closing.push_back(window.id()); });
	shell.onQuitRequest([&quitting](ui::Window& window) { quitting.push_back(window.id()); });
	const auto stepUntil = [&shell](const auto& done)
	{
		for (int i = 0; i < 100 && !done(); ++i)
			shell.step(milliseconds(1));
		return done();
	};

	// A window other than the main window: its handler runs, and it closes.
	fixture.call("ui_close", {{"window", other}});
	CHECK(stepUntil([&shell, other] { return shell.find(other) == nullptr; }));
	CHECK(closing == std::vector<ui::WindowId>{other});

	// The main window, as the default, and quit ask the quit request handler, which decides.
	fixture.call("ui_close");
	CHECK(stepUntil([&quitting] { return quitting.size() == 1; }));
	fixture.call("ui_close", {{"quit", true}});
	CHECK(stepUntil([&quitting] { return quitting.size() == 2; }));
	CHECK(quitting == std::vector<ui::WindowId>{main, main});
	CHECK(closing.size() == 1);
	CHECK(shell.running());

	CHECK_THAT(fixture.fail("ui_close", {{"window", 99}}), ContainsSubstring("no window 99"));
	CHECK_THAT(fixture.fail("ui_close", {{"window", main}, {"quit", true}}), ContainsSubstring("leave window out"));
	CHECK_THAT(fixture.fail("ui_close", {{"quit", "yes"}}), ContainsSubstring("quit"));

	// Without a handler, quit quits.
	shell.onQuitRequest({});
	fixture.call("ui_close", {{"quit", true}});
	CHECK(stepUntil([&shell] { return !shell.running(); }));
}

TEST_CASE("Automation::close posts the request: nothing closes or runs before the shell's next step", "[unit]")
{
	std::vector<ui::WindowId> closing;  // before the fixture, whose shell holds the handlers
	std::vector<ui::WindowId> quitting; // that record into them
	Fixture fixture;
	ui::Shell& shell = fixture.ui.shell;
	const ui::WindowId other = fixture.open({800, 100, 400, 300}, "boxes.rml")->id();
	shell.onCloseRequest([&closing](ui::Window& window) { closing.push_back(window.id()); });
	shell.onQuitRequest([&quitting](ui::Window& window) { quitting.push_back(window.id()); });
	ui::Automation automation(shell);

	// The call returns with the window open and no handler run, as it would if it acted at once.
	automation.close(other, false);
	automation.close(std::nullopt, true);
	CHECK(shell.find(other) != nullptr);
	CHECK(closing.empty());
	CHECK(quitting.empty());

	// The next step runs both, in the order they were asked.
	shell.step(milliseconds(0));
	CHECK(shell.find(other) == nullptr);
	CHECK(closing == std::vector<ui::WindowId>{other});
	CHECK(quitting.size() == 1);
}

TEST_CASE("ui_menu_bar lists the system menu bar's menus and chooses their items", "[unit]")
{
	Fixture fixture;
	CHECK_THAT(fixture.fail("ui_menu_bar", Json::object()), ContainsSubstring("in the windows"));
	int saved = 0;
	fixture.ui.shell.setSystemMenuBar({{{"file", "File"}, {"empty", "Empty"}}, [&saved](const std::string& menu)
		{
			std::vector<ui::SystemMenuItem> items;
			if (menu == "file")
			{
				items.push_back({"Save", ui::parseKeys("Mod+S"), true, true, {}, [&saved] { ++saved; }});
				items.push_back({"Revert", {}, false, false, {}, [] { FAIL("it is disabled"); }});
				items.emplace_back();
				items.push_back({"Import", {}, true, false, {{"MIDI File...", {}, true, false, {}, [] {}}}, {}});
			}
			return items;
		}});
	const Json menus = fixture.call("ui_menu_bar").at("menus");
	REQUIRE(menus.size() == 2);
	CHECK(menus[0].at("text") == "File");
	CHECK(menus[0].at("items") ==
		Json{{{"text", "Save"}, {"enabled", true}, {"checked", true}, {"key", ui::keyName(ui::parseKeys("Mod+S"))}},
			{{"text", "Revert"}, {"enabled", false}, {"checked", false}}, Json::object(),
			{{"text", "Import"}, {"enabled", true}, {"checked", false},
				{"items", Json::array({{{"text", "MIDI File..."}, {"enabled", true}, {"checked", false}}})}}});
	CHECK(!menus[1].contains("items"));
	CHECK(saved == 0);
	fixture.call("ui_menu_bar", {{"item", {"File", "Save"}}});
	CHECK(saved == 1);
	fixture.call("ui_menu_bar", {{"item", {"File", "Import", "MIDI File..."}}});
	CHECK_THAT(fixture.fail("ui_menu_bar", {{"item", {"File", "Revert"}}}), ContainsSubstring("disabled"));
	CHECK_THAT(fixture.fail("ui_menu_bar", {{"item", {"File", "Import"}}}), ContainsSubstring("is a menu"));
	CHECK_THAT(fixture.fail("ui_menu_bar", {{"item", {"File", "Load"}}}), ContainsSubstring("no menu item Load"));
	CHECK(saved == 1);
}

TEST_CASE("ui_file_dialog lists the file dialogs that wait and answers them as the user would", "[unit]")
{
	Fixture fixture;
	CHECK(fixture.call("ui_file_dialog").at("dialogs").empty());
	std::vector<ui::FileDialogResult> results;
	const auto record = [&results](const ui::FileDialogResult& result) { results.push_back(result); };
	ui::FileDialog open;
	open.title = "Open Project";
	open.filters = {{"DAWproject", "dawproject"}};
	fixture.ui.shell.showFileDialog(open, record);
	ui::FileDialog folder;
	folder.kind = ui::FileDialogKind::Folder;
	fixture.ui.shell.showFileDialog(folder, record);

	const Json dialogs = fixture.call("ui_file_dialog").at("dialogs");
	REQUIRE(dialogs.size() == 2);
	CHECK(dialogs[0].at("kind") == "open");
	CHECK(dialogs[0].at("title") == "Open Project");
	CHECK(dialogs[0].at("filters") == Json::parse(R"([{"name": "DAWproject", "extensions": "dawproject"}])"));
	CHECK(dialogs[1].at("kind") == "folder");

	const Json left =
		fixture.call("ui_file_dialog", {{"dialog", dialogs[0].at("id")}, {"files", {"song.dawproject"}}}).at("dialogs");
	CHECK(left.size() == 1);
	REQUIRE(results.size() == 1);
	CHECK(results[0].files == std::vector<std::filesystem::path>{"song.dawproject"});
	CHECK(fixture.call("ui_file_dialog", {{"dialog", dialogs[1].at("id")}}).at("dialogs").empty());
	REQUIRE(results.size() == 2);
	CHECK(results[1].cancelled());
	CHECK_THAT(fixture.fail("ui_file_dialog", {{"dialog", 99}}), ContainsSubstring("99"));
}
