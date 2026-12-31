// SPDX-License-Identifier: GPL-3.0-or-later
// RmlUi in GNUbase (#49): text in fonts loaded through FreeType, files with any name, custom elements, data models,
// live reload and the shell's periodic tasks, on the fake window system. tests/window_tests.cpp draws a sample
// document through SDL_GPU and compares it with a golden image.
#include "platform/log.h"
#include "testutils/fakeui.h"
#include "testutils/testutils.h"
#include "ui/datamodel.h"
#include "ui/livereload.h"
#include "ui/rmlui.h"
#include "ui/shell.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/Factory.h>
#include <RmlUi/Core/Input.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase;
using std::chrono::milliseconds;

namespace
{
	// One of GNUbase's fonts (resources/fonts).
	std::filesystem::path font(const char* name)
	{
		return std::filesystem::path(GNUBASE_RESOURCES_DIR) / "fonts" / "Inter" / name;
	}

	// The fake UI with one window.
	struct OneWindow
	{
		static ui::WindowSpec spec()
		{
			ui::WindowSpec spec;
			spec.bounds = ui::Rect{100, 100, 800, 600};
			return spec;
		}

		test::FakeUi ui{{{1, "Monitor", {0, 0, 1920, 1080}, {0, 0, 1920, 1080}, 1.0F}}};
		ui::Window& window = ui.shell.open(spec());
	};

	Rml::ElementDocument& show(ui::Window& window, const std::string& rml)
	{
		Rml::ElementDocument* document = window.context().LoadDocumentFromMemory(rml);
		REQUIRE(document != nullptr);
		document->Show();
		return *document;
	}

	// The element with the id in any of the window's documents.
	Rml::Element& find(const ui::Window& window, const char* id)
	{
		Rml::Element* found = nullptr;
		for (int i = 0; i < window.context().GetNumDocuments() && found == nullptr; ++i)
			found = window.context().GetDocument(i)->GetElementById(id);
		REQUIRE(found != nullptr);
		return *found;
	}

	void write(const std::filesystem::path& file, const std::string& text)
	{
		std::ofstream out(file, std::ios::binary);
		out << text;
		out.close();
		REQUIRE(out.good());
	}

	// Rewrites the file and moves its modification time on, so that the change shows even on file systems that keep
	// times in whole seconds.
	void change(const std::filesystem::path& file, const std::string& text)
	{
		const std::filesystem::file_time_type before = std::filesystem::last_write_time(file);
		write(file, text);
		std::filesystem::last_write_time(file, before + std::chrono::seconds(2));
	}

	// An element that GNUbase code changes: it asks its window to draw through RmlUi.
	class Lamp final : public Rml::Element
	{
	public:
		explicit Lamp(const Rml::String& tag) : Rml::Element(tag) {}

		void light()
		{
			SetClass("lit", true);
			if (Rml::Context* context = GetContext())
				context->RequestNextUpdate(0);
		}
	};

	// A window with a drop-down in a box.
	struct OneDropDown : OneWindow
	{
		OneDropDown()
		{
			REQUIRE(ui::RmlUi::loadFont(font("Inter-Regular.ttf")));
			show(window, R"(<rml><head><style>
					body, div, select { display: block; font-family: Inter; font-size: 20dp; }
				</style></head>
				<body id="body"><div id="box"><select id="list"><option value="a" selected="">A</option>
					<option value="b">B</option></select></div></body></rml>)");
			ui.shell.step(milliseconds(0));
		}

		Rml::ElementFormControlSelect& list() const
		{
			auto* select = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(&find(window, "list"));
			REQUIRE(select != nullptr);
			return *select;
		}
	};
}

TEST_CASE("text is laid out in fonts loaded through FreeType", "[unit]")
{
	OneWindow fixture;
	REQUIRE(ui::RmlUi::loadFont(font("Inter-Regular.ttf")));
	CHECK_FALSE(ui::RmlUi::loadFont(font("missing.ttf")));
	show(fixture.window, R"(<rml><head><style>
			body { display: block; font-family: Inter; font-size: 20dp; }
			span { display: inline-block; }
		</style></head>
		<body><span id="short">Hi</span><span id="long">Hello, world</span></body></rml>)");
	fixture.ui.shell.step(milliseconds(0));
	const float shortWidth = find(fixture.window, "short").GetClientWidth();
	const float longWidth = find(fixture.window, "long").GetClientWidth();
	CHECK(shortWidth > 10.0F);
	CHECK(longWidth > 4.0F * shortWidth);
	CHECK(find(fixture.window, "long").GetClientHeight() >= 20.0F);

	// At twice the scale FreeType renders the glyphs at twice the size, so the text is about twice as wide.
	fixture.ui.shell.setUiScale(2.0F);
	fixture.ui.shell.step(milliseconds(0));
	CHECK(find(fixture.window, "long").GetClientWidth() == Catch::Approx(2.0F * longWidth).margin(4.0F));
}

TEST_CASE("documents, style sheets and fonts load from paths with any characters", "[unit]")
{
	OneWindow fixture;
	const test::TempDir temp;
	const std::filesystem::path folder = temp.path() / std::filesystem::u8path("Größe 音 Ordner");
	std::filesystem::create_directories(folder);
	write(folder / std::filesystem::u8path("Ölfarbe.rcss"), "#box { display: block; width: 123dp; height: 10dp; }");
	write(folder / std::filesystem::u8path("Übersicht.rml"),
		R"(<rml><head><link type="text/rcss" href="Ölfarbe.rcss"/></head><body><div id="box"/></body></rml>)");
	std::filesystem::copy_file(font("Inter-Regular.ttf"), folder / std::filesystem::u8path("Schrift ß.ttf"));

	CHECK(ui::RmlUi::loadFont(folder / std::filesystem::u8path("Schrift ß.ttf")));
	Rml::ElementDocument* document =
		fixture.window.context().LoadDocument((folder / std::filesystem::u8path("Übersicht.rml")).generic_u8string());
	REQUIRE(document != nullptr);
	document->Show();
	fixture.ui.shell.step(milliseconds(0));
	CHECK(find(fixture.window, "box").GetClientWidth() == 123.0F);
	CHECK(fixture.ui.rmlui.files().hasRead(folder / std::filesystem::u8path("Ölfarbe.rcss")));
}

TEST_CASE("every style sheet in the resources parses without a warning or an error", "[unit]")
{
	const OneWindow fixture; // RmlUi running, so that its parser can read style sheets
	const test::TempDir temp;
	const std::filesystem::path log = temp.path() / "style-sheets.log";
	{
		const logging::Session session(log);
		std::vector<std::filesystem::path> sheets;
		for (const auto& entry :
			std::filesystem::recursive_directory_iterator(std::filesystem::path(GNUBASE_RESOURCES_DIR)))
			if (entry.is_regular_file() && entry.path().extension() == ".rcss")
				sheets.push_back(entry.path());
		CHECK(sheets.size() > 20);
		for (const std::filesystem::path& sheet : sheets)
		{
			INFO(sheet);
			CHECK(Rml::Factory::InstanceStyleSheetFile(sheet.generic_u8string()) != nullptr);
		}
	}
	// RmlUi reports what it can't parse as a warning or an error, and ui::SystemInterface logs that.
	// logging::writeLine pads the level to seven characters, so read it as a word rather than matching the padding.
	std::istringstream lines(test::readText(log));
	std::string problems;
	for (std::string line; std::getline(lines, line);)
	{
		std::istringstream fields(line);
		double seconds = 0.0;
		std::string level;
		if (!(fields >> seconds >> level))
			continue;
		if (line.find("RmlUi:") != std::string::npos && (level == "warning" || level == "error"))
			problems += "\n" + line;
	}
	INFO(problems);
	CHECK(problems.empty());
}

TEST_CASE("the file interface reports each change of a file RmlUi read once", "[unit]")
{
	OneWindow fixture;
	const test::TempDir temp;
	const std::filesystem::path file = temp.path() / "panel.rml";
	write(file, "<rml><body/></rml>");
	REQUIRE(fixture.window.context().LoadDocument(file.generic_u8string()) != nullptr);
	ui::FileInterface& files = fixture.ui.rmlui.files();
	CHECK(files.changedFiles().empty());

	change(file, "<rml><body><p/></body></rml>");
	const std::vector<std::filesystem::path> changed = files.changedFiles();
	REQUIRE(changed.size() == 1);
	CHECK(std::filesystem::equivalent(changed.front(), file));
	CHECK(files.changedFiles().empty());

	// While an editor saves a file it may be missing for a moment; that's not a change yet.
	std::filesystem::remove(file);
	CHECK(files.changedFiles().empty());
}

TEST_CASE("documents get registered custom elements, which can ask their window to draw", "[unit]")
{
	OneWindow fixture;
	fixture.ui.rmlui.registerElement<Lamp>("test-lamp");
	show(fixture.window, R"(<rml><body><test-lamp id="lamp"/></body></rml>)");
	auto* lamp = dynamic_cast<Lamp*>(&find(fixture.window, "lamp"));
	REQUIRE(lamp != nullptr);
	fixture.ui.shell.step(milliseconds(0));
	CHECK(fixture.window.frames() == 1);
	CHECK_FALSE(fixture.ui.shell.idleTimeout().has_value());

	lamp->light();
	CHECK(fixture.ui.shell.idleTimeout() == milliseconds(0));
	fixture.ui.shell.step(milliseconds(0));
	CHECK(fixture.window.frames() == 2);
	CHECK_FALSE(fixture.ui.shell.idleTimeout().has_value());
}

TEST_CASE("a data model shows its variables and draws the window again when they change", "[unit]")
{
	OneWindow fixture;
	int tracks = 3;
	{
		ui::DataModel model(fixture.window.context(), "project");
		REQUIRE(model.constructor().Bind("tracks", &tracks));
		show(fixture.window, R"(<rml><body data-model="project"><p id="count">{{tracks}} tracks</p></body></rml>)");
		fixture.ui.shell.step(milliseconds(0));
		CHECK(find(fixture.window, "count").GetInnerRML() == "3 tracks");
		CHECK_FALSE(fixture.ui.shell.idleTimeout().has_value());

		tracks = 4;
		model.changed("tracks");
		CHECK(fixture.ui.shell.idleTimeout() == milliseconds(0));
		fixture.ui.shell.step(milliseconds(0));
		CHECK(fixture.window.frames() == 2);
		CHECK(find(fixture.window, "count").GetInnerRML() == "4 tracks");

		CHECK_THROWS_AS(ui::DataModel(fixture.window.context(), "project"), std::runtime_error);
	}
	// The model was removed with the object, so the name is free again.
	const ui::DataModel again(fixture.window.context(), "project");
	CHECK(again.name() == "project");
}

TEST_CASE("a data model whose window closed first does nothing", "[unit]")
{
	OneWindow fixture;
	int tracks = 3;
	const ui::Window& other = fixture.ui.shell.open(OneWindow::spec());
	ui::DataModel model(other.context(), "project");
	REQUIRE(model.constructor().Bind("tracks", &tracks));
	fixture.ui.shell.close(other.id());
	model.changed("tracks");
	model.changedAll();
}

TEST_CASE("live reload loads documents again when their RML or RCSS files change", "[unit]")
{
	OneWindow fixture;
	const test::TempDir temp;
	const std::filesystem::path rml = temp.path() / "panel.rml";
	const std::filesystem::path rcss = temp.path() / "panel.rcss";
	write(rcss, "body { display: block; } #box { display: block; width: 100dp; height: 10dp; }");
	write(rml, R"(<rml><head><link type="text/rcss" href="panel.rcss"/></head>
		<body data-model="panel"><div id="box"/><p id="name">{{name}}</p></body></rml>)");
	std::string name = "Audio 1";
	ui::DataModel model(fixture.window.context(), "panel");
	REQUIRE(model.constructor().Bind("name", &name));
	Rml::ElementDocument* panel = fixture.window.context().LoadDocument(rml.generic_u8string());
	REQUIRE(panel != nullptr);
	panel->Show();
	Rml::ElementDocument* hidden = fixture.window.context().LoadDocument(rml.generic_u8string());
	REQUIRE(hidden != nullptr);
	show(fixture.window, R"(<rml><body><p id="memory">from memory</p></body></rml>)");
	fixture.ui.shell.step(milliseconds(0));
	ui::FileInterface& files = fixture.ui.rmlui.files();
	CHECK(ui::reloadChangedDocuments(files, fixture.ui.shell) == 0); // nothing changed

	SECTION("a style sheet changes")
	{
		change(rcss, "body { display: block; } #box { display: block; width: 150dp; height: 10dp; }");
		CHECK(ui::reloadChangedDocuments(files, fixture.ui.shell) == 2);
		CHECK(fixture.window.renderRequested());
		fixture.ui.shell.step(milliseconds(0));
		CHECK(find(fixture.window, "box").GetClientWidth() == 150.0F);
	}
	SECTION("a document changes")
	{
		change(rml, R"(<rml><head><link type="text/rcss" href="panel.rcss"/></head>
			<body data-model="panel"><div id="box"/><h1 id="title">{{name}}</h1></body></rml>)");
		CHECK(ui::reloadChangedDocuments(files, fixture.ui.shell) == 2);
		fixture.ui.shell.step(milliseconds(0));
		CHECK(find(fixture.window, "title").GetInnerRML() == "Audio 1"); // still bound to the data model
	}
	// The documents are loaded again in their places: shown or hidden as before, and the one from memory kept.
	REQUIRE(fixture.window.context().GetNumDocuments() == 3);
	CHECK(fixture.window.context().GetDocument(0)->GetElementById("memory") != nullptr);
	CHECK(fixture.window.context().GetDocument(1)->IsVisible());
	CHECK_FALSE(fixture.window.context().GetDocument(2)->IsVisible());
	CHECK(ui::reloadChangedDocuments(files, fixture.ui.shell) == 0);
}

TEST_CASE("live reload tells a document that it was loaded again, and which document takes its place", "[unit]")
{
	// What the event says, while the old document is still there. It outlives the documents.
	struct Listener final : Rml::EventListener
	{
		void ProcessEvent(Rml::Event& event) override
		{
			loaded = static_cast<Rml::ElementDocument*>(event.GetParameter<void*>("document", nullptr));
			oldShown = event.GetTargetElement()->IsVisible();
			loadedShown = loaded != nullptr && loaded->IsVisible();
			++count;
		}
		Rml::ElementDocument* loaded = nullptr;
		bool oldShown = false;
		bool loadedShown = false;
		int count = 0;
	} listener;

	OneWindow fixture;
	const test::TempDir temp;
	const std::filesystem::path rml = temp.path() / "panel.rml";
	write(rml, R"(<rml><head><title>Panel</title></head><body><p id="name">Audio 1</p></body></rml>)");
	Rml::ElementDocument* old = fixture.window.context().LoadDocument(rml.generic_u8string());
	REQUIRE(old != nullptr);
	old->Show();
	old->AddEventListener(ui::g_documentReloadEvent, &listener);
	fixture.ui.shell.step(milliseconds(0));

	change(rml, R"(<rml><head><title>Panel</title></head><body><h1 id="name">Audio 1</h1></body></rml>)");
	CHECK(ui::reloadChangedDocuments(fixture.ui.rmlui.files(), fixture.ui.shell) == 1);
	CHECK(listener.count == 1);
	CHECK(listener.oldShown);
	CHECK(listener.loadedShown);
	REQUIRE(listener.loaded != nullptr);
	CHECK(listener.loaded != old);
	REQUIRE(listener.loaded->GetElementById("name") != nullptr);
	CHECK(listener.loaded->GetElementById("name")->GetTagName() == "h1");
	fixture.ui.shell.step(milliseconds(0));
	REQUIRE(fixture.window.context().GetNumDocuments() == 1);
	CHECK(fixture.window.context().GetDocument(0) == listener.loaded);
}

TEST_CASE("a click into the placeholder of an empty text field puts the cursor where typing starts", "[unit]")
{
	OneWindow fixture;
	REQUIRE(ui::RmlUi::loadFont(font("Inter-Regular.ttf")));
	// Placeholders longer than the empty value's buffer, so that AddressSanitizer sees a read past it (#3320).
	show(fixture.window, R"(<rml><head><style>
			body, div, input, textarea { display: block; font-family: Inter; font-size: 20dp; }
			input, textarea { width: 360dp; }
			textarea { height: 120dp; }
		</style></head>
		<body><input type="text" id="line" placeholder="Search in all of the settings"/>
			<textarea id="lines" placeholder="The first of the lines&#10;and the second of them"></textarea></body></rml>)");
	fixture.ui.shell.step(milliseconds(0));
	const auto [id, y] = GENERATE(std::pair{"line", 10}, std::pair{"lines", 30}); // 30: in the second line
	auto* field = rmlui_dynamic_cast<Rml::ElementFormControl*>(&find(fixture.window, id));
	REQUIRE(field != nullptr);
	Rml::Context& context = fixture.window.context();
	const Rml::Vector2f start = field->GetAbsoluteOffset(Rml::BoxArea::Content);
	context.ProcessMouseMove(static_cast<int>(start.x) + 150, static_cast<int>(start.y) + y, 0);
	REQUIRE(context.GetHoverElement() == field);
	context.ProcessMouseButtonDown(0, 0);
	context.ProcessMouseButtonUp(0, 0);
	CHECK(field->GetValue().empty());
	context.ProcessTextInput("ab");
	CHECK(field->GetValue() == "ab");
}

TEST_CASE("an element moved out of a removed one forgets it before the next layout", "[unit]")
{
	OneWindow fixture;
	show(fixture.window, R"(<rml><head><style>
			body, div { display: block; }
			body { width: 300dp; }
			#panel, #other { height: 100dp; }
		</style></head>
		<body><div id="old"><div id="panel"><div id="inner"><div id="innermost"/></div></div></div><div id="other"/></body></rml>)");
	fixture.ui.shell.step(milliseconds(0));
	Rml::Context& context = fixture.window.context();
	Rml::Element& old = find(fixture.window, "old");
	Rml::Element& panel = find(fixture.window, "panel");
	Rml::Element& inner = find(fixture.window, "inner");
	Rml::Element& innermost = find(fixture.window, "innermost");
	context.ProcessMouseMove(10, 10, 0);
	REQUIRE(context.GetHoverElement()->GetId() == "panel");
	REQUIRE(panel.GetOffsetParent() == &old);
	REQUIRE(innermost.GetOffsetParent() == &inner);

	// As docking moves a panel to another zone, whose old one goes. The update looks for the element under the mouse
	// before it lays out (#3320).
	Rml::ElementPtr moved = old.RemoveChild(&panel);
	CHECK(panel.GetOffsetParent() == nullptr);
	CHECK(inner.GetOffsetParent() == &panel);
	CHECK(innermost.GetOffsetParent() == &inner);
	Rml::Element& other = find(fixture.window, "other");
	other.AppendChild(std::move(moved));
	old.GetParentNode()->RemoveChild(&old).reset();
	context.Update();
	CHECK(panel.GetOffsetParent() == &other);
	CHECK(context.GetHoverElement()->GetId() == "panel");
}

TEST_CASE("the shell runs periodic tasks between its waits for events", "[unit]")
{
	OneWindow fixture;
	fixture.ui.shell.step(milliseconds(0));
	int runs = 0;
	fixture.ui.shell.every(milliseconds(5), [&runs] { ++runs; });
	const std::optional<milliseconds> timeout = fixture.ui.shell.idleTimeout();
	REQUIRE(timeout.has_value());
	CHECK(timeout.value_or(milliseconds::max()) <= milliseconds(5));

	std::this_thread::sleep_for(milliseconds(6));
	fixture.ui.shell.step(milliseconds(0));
	CHECK(runs == 1);
	fixture.ui.shell.step(milliseconds(0));
	CHECK(runs == 1); // not due again yet
}

TEST_CASE("a drop-down removed while it is open no longer listens to the document's scrolling", "[unit]")
{
	// Replaces the markup around the drop-down, as a handler that rebuilds its panel does.
	struct Clearer final : Rml::EventListener
	{
		explicit Clearer(Rml::Element& parent) : box(parent) {}

		void ProcessEvent(Rml::Event& /*event*/) override
		{
			++changes;
			box.SetInnerRML("");
		}

		Rml::Element& box;
		int changes = 0;
	};

	const OneDropDown fixture;
	Rml::Element& body = find(fixture.window, "body");
	Rml::Element& box = find(fixture.window, "box");
	const auto listensToScroll = [&body]
	{ return body.GetEventDispatcherSummary().find("scroll") != std::string::npos; };
	REQUIRE_FALSE(listensToScroll());
	fixture.list().Click(); // opens it without giving it the focus, as a script does
	REQUIRE(fixture.list().IsSelectBoxVisible());
	REQUIRE(listensToScroll());

	SECTION("destroyed with the markup around it")
	{
		box.SetInnerRML("");
		CHECK_FALSE(listensToScroll());
	}
	SECTION("taken out, closed and destroyed later")
	{
		Rml::ElementFormControlSelect& list = fixture.list();
		Rml::ElementPtr taken = box.RemoveChild(&list);
		list.HideSelectBox();
		CHECK_FALSE(listensToScroll());
		taken.reset();
	}
	SECTION("replaced by the change event of a click on an option")
	{
		Clearer clearer(box);
		box.AddEventListener(Rml::EventId::Change, &clearer);
		fixture.list().GetOption(1)->Click();
		box.RemoveEventListener(Rml::EventId::Change, &clearer);
		CHECK(clearer.changes == 1);
		CHECK(box.GetNumChildren() == 0);
		CHECK_FALSE(listensToScroll());
	}
	fixture.window.context().Update(); // frees what an event replaced
	body.DispatchEvent(Rml::EventId::Scroll, Rml::Dictionary());
}

TEST_CASE("a drop-down whose change event destroys it leaves its freed memory alone", "[unit]")
{
	static constexpr char mark = 0x55; // neither true nor false, as the widget writes flags

	// Destroys the drop-down at once and takes the memory that this frees: blocks in every size the widget could have.
	struct Remover final : Rml::EventListener
	{
		explicit Remover(Rml::Element& parent) : box(parent) {}

		void ProcessEvent(Rml::Event& /*event*/) override
		{
			++changes;
			box.RemoveChild(box.GetFirstChild()).reset();
			for (size_t size = 64; size <= 192; size += 8)
				for (int i = 0; i < 1000; ++i)
					taken.push_back(std::make_unique<std::vector<char>>(size, mark));
		}

		Rml::Element& box;
		std::vector<std::unique_ptr<std::vector<char>>> taken;
		int changes = 0;
	};

	const OneDropDown fixture;
	Rml::Element& box = find(fixture.window, "box");
	Remover remover(box);
	Rml::ElementFormControlSelect& list = fixture.list();
	list.Click(); // opens it
	SECTION("chosen with a key")
	{
		list.Focus();
		box.AddEventListener(Rml::EventId::Change, &remover);
		fixture.window.context().ProcessKeyDown(Rml::Input::KI_DOWN, 0);
	}
	SECTION("chosen with a click")
	{
		box.AddEventListener(Rml::EventId::Change, &remover);
		list.GetOption(1)->Click();
	}
	SECTION("set by code")
	{
		box.AddEventListener(Rml::EventId::Change, &remover);
		list.SetValue("b");
	}
	SECTION("set back by closing it without a choice")
	{
		list.SetValue("b");
		box.AddEventListener(Rml::EventId::Change, &remover);
		list.CancelSelectBox();
	}
	box.RemoveEventListener(Rml::EventId::Change, &remover);
	CHECK(remover.changes == 1);
	CHECK(std::all_of(remover.taken.begin(), remover.taken.end(), [](const auto& block)
		{ return std::all_of(block->begin(), block->end(), [](char byte) { return byte == mark; }); }));
}

TEST_CASE("a drop-down filled again by the change event of its update selects one of the new options", "[unit]")
{
	struct Filler final : Rml::EventListener
	{
		void ProcessEvent(Rml::Event& event) override
		{
			if (std::exchange(filled, true))
				return; // the new options tell their changes too
			auto* list = rmlui_dynamic_cast<Rml::ElementFormControlSelect*>(event.GetTargetElement());
			REQUIRE(list != nullptr);
			list->RemoveAll();
			list->Add("C", "c");
			list->Add("D", "d");
		}
		bool filled = false;
	} filler;

	const OneDropDown fixture;
	Rml::ElementFormControlSelect& list = fixture.list();
	list.Remove(0); // the selected option, so the next update selects another one
	list.AddEventListener(Rml::EventId::Change, &filler);
	fixture.window.context().Update();
	REQUIRE(filler.filled);
	CHECK(fixture.window.context().GetNextUpdateDelay() == 0); // asks for the update that selects the new option
	fixture.window.context().Update();
	CHECK(list.GetSelection() == 0);
	CHECK(list.GetValue() == "c");
	list.RemoveEventListener(Rml::EventId::Change, &filler);
}
