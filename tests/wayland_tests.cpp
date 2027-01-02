// SPDX-License-Identifier: GPL-3.0-or-later
// Drags between GNUbase's windows on native Wayland, where no window knows where it is: SDL's Wayland driver and the
// window system's drag-and-drop against a compositor of the tests' own (wayland/compositor.h), without a screen, and
// against KDE's (wayland/kwin.h) where it is installed.
#include "testutils/environment.h"
#include "testutils/fakeui.h"
#include "testutils/testutils.h"
#include "ui/rmlui.h"
#include "ui/sdlwindowsystem.h"
#include "ui/shell.h"
#include "uiapp.h"
#include "wayland/compositor.h"
#include "wayland/kwin.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/EventListener.h>
#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <chrono>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>

#if __has_include(<sanitizer/lsan_interface.h>)
#include <sanitizer/lsan_interface.h>
// Null where the build has no LeakSanitizer.
#pragma weak __lsan_disable
#pragma weak __lsan_enable
#define GNUBASE_LSAN_INTERFACE
#endif

using namespace gnubase;
using std::chrono::milliseconds;

namespace
{
	// LeakSanitizer doesn't report what this thread allocates as long as one of these lives.
	struct LeaksAllowed
	{
		LeaksAllowed()
		{
#ifdef GNUBASE_LSAN_INTERFACE
			if (__lsan_disable != nullptr)
				__lsan_disable();
#endif
		}
		~LeaksAllowed()
		{
#ifdef GNUBASE_LSAN_INTERFACE
			if (__lsan_enable != nullptr)
				__lsan_enable();
#endif
		}
		LeaksAllowed(const LeaksAllowed&) = delete;
		LeaksAllowed& operator=(const LeaksAllowed&) = delete;
		LeaksAllowed(LeaksAllowed&&) = delete;
		LeaksAllowed& operator=(LeaksAllowed&&) = delete;
	};

	// SDL's Wayland driver, whatever the machine has a display for.
	struct Hints
	{
		Hints()
		{
			SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "wayland", SDL_HINT_OVERRIDE);
			SDL_SetHint(SDL_HINT_VIDEO_WAYLAND_ALLOW_LIBDECOR, "0"); // no window frames, which load GTK
		}
		~Hints()
		{
			SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
			SDL_ResetHint(SDL_HINT_VIDEO_WAYLAND_ALLOW_LIBDECOR);
		}
		Hints(const Hints&) = delete;
		Hints& operator=(const Hints&) = delete;
		Hints(Hints&&) = delete;
		Hints& operator=(Hints&&) = delete;
	};

	// Two windows, "source" with a draggable element from 0 to 100 in both directions, and "target".
	struct Fixture final : Rml::EventListener
	{
		Fixture()
		{
			REQUIRE(windows.driver() == std::string("wayland"));
			REQUIRE(!windows.windowPositionsKnown());
			source = &open("source");
			target = &open("target");
			Rml::ElementDocument* document =
				source->context().LoadDocument(std::string(GNUBASE_TEST_DATA_DIR) + "/ui/drop.rml");
			REQUIRE(document != nullptr);
			document->Show();
			Rml::Element* left = document->GetElementById("left");
			left->SetProperty("drag", "drag");
			left->AddEventListener(Rml::EventId::Dragstart, this);
			left->AddEventListener(Rml::EventId::Drag, this);
			left->AddEventListener(Rml::EventId::Dragend, this);
			shell.onDragOut([this](ui::Window& window) { return &window == source; });
			step(); // lays the document out, for the mouse to find the element
			compositor.move("source", 20, 20);
			compositor.press();
			compositor.move("source", 40, 30);
			REQUIRE(until([this] { return started; }));
		}

		ui::Window& open(const char* title)
		{
			ui::WindowSpec spec;
			spec.title = title;
			spec.size = {400, 300};
			return shell.open(spec);
		}

		void step() { shell.step(milliseconds(10)); }

		// Steps the shell until done, which nothing but a failure keeps from coming.
		template <typename Done> bool until(Done done)
		{
			const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
			while (!done())
			{
				if (std::chrono::steady_clock::now() > end)
					return false;
				step();
			}
			return true;
		}

		void ProcessEvent(Rml::Event& event) override
		{
			const Rml::Vector2f at{
				event.GetParameter<float>("mouse_x", 0.0F), event.GetParameter<float>("mouse_y", 0.0F)};
			if (event.GetId() == Rml::EventId::Dragstart)
				started = true;
			mouse = at;
			if (event.GetId() != Rml::EventId::Dragend)
				return;
			++ends;
			dropped = shell.windowPoint(source->id(), target->id(), at.x, at.y);
		}

		bool started = false;
		int ends = 0;
		Rml::Vector2f mouse;                  // where the drag is in the source window
		std::optional<Rml::Vector2f> dropped; // where it ended in the target window

		test::TempDir dir;
		test::Environment runtimeDirectory{"XDG_RUNTIME_DIR", dir.path().string()};
		test::Environment display{"WAYLAND_DISPLAY", test::Compositor::g_socket};
		test::Compositor compositor;
		Hints hints;
		ui::SdlWindowSystem windows;
		test::NullRenderer renderer{windows};
		ui::RmlUi rmlui{windows};
		ui::Shell shell{windows, renderer};
		ui::Window* source = nullptr;
		ui::Window* target = nullptr;
	};

	// What SDL tells of the window system's drags.
	struct Drags
	{
		Drags() { SDL_AddEventWatch(watch, this); }
		~Drags() { SDL_RemoveEventWatch(watch, this); }
		Drags(const Drags&) = delete;
		Drags& operator=(const Drags&) = delete;
		Drags(Drags&&) = delete;
		Drags& operator=(Drags&&) = delete;

		static bool SDLCALL watch(void* data, SDL_Event* event)
		{
			Drags& drags = *static_cast<Drags*>(data);
			if (event->type == SDL_EVENT_DROP_POSITION)
			{
				drags.over = event->drop.windowID;
				drags.at = {event->drop.x, event->drop.y};
			}
			else if (event->type == SDL_EVENT_DROP_COMPLETE)
			{
				drags.over = 0;
			}
			else if (event->type == SDL_EVENT_DRAG_FINISHED)
			{
				++drags.finished;
			}
			return true;
		}

		SDL_WindowID over = 0; // the window under the drag
		Rml::Vector2f at;      // where in it
		int finished = 0;
	};
}

TEST_CASE("on Wayland a drag that leaves its window is dropped on another one by the compositor", "[integration]")
{
	Fixture f;
	f.compositor.move("source", 450, 120); // the button keeps the mouse in the source window
	REQUIRE(f.until([&] { return f.compositor.dragging(); }));
	CHECK(f.ends == 0); // though SDL let the button go

	SECTION("dropped on the other window")
	{
		f.compositor.move("target", 10, 20);
		f.compositor.move("target", 70, 80);
		REQUIRE(f.until([&] { return f.compositor.accepted(); }));
		CHECK(f.ends == 0);
		f.compositor.release();
		REQUIRE(f.until([&] { return f.ends == 1; }));
		CHECK(f.dropped == Rml::Vector2f(70.0F, 80.0F));
		CHECK(f.mouse == Rml::Vector2f(450.0F, 120.0F)); // outside the source window
	}
	SECTION("over the other window, back and dropped in its own")
	{
		f.compositor.move("target", 10, 20);
		f.compositor.move("source", 60, 70);
		REQUIRE(f.until([&] { return f.mouse == Rml::Vector2f(60.0F, 70.0F); }));
		REQUIRE(f.until([&] { return f.compositor.accepted(); }));
		CHECK(f.ends == 0);
		f.compositor.release();
		REQUIRE(f.until([&] { return f.ends == 1; }));
		CHECK(f.mouse == Rml::Vector2f(60.0F, 70.0F));
		CHECK_FALSE(f.dropped.has_value());
	}
	SECTION("dropped on no window")
	{
		f.compositor.move("source", 60, 70);
		f.compositor.move("", 0, 0);
		f.compositor.release();
		REQUIRE(f.until([&] { return f.ends == 1; }));
		CHECK(f.mouse == Rml::Vector2f(450.0F, 120.0F));
		CHECK_FALSE(f.dropped.has_value());
	}
	SECTION("the window it is over closes")
	{
		f.compositor.move("target", 10, 20);
		f.step();
		f.shell.close(f.target->id());
		f.target = f.source;
		f.compositor.move("", 0, 0);
		f.compositor.release();
		REQUIRE(f.until([&] { return f.ends == 1; }));
	}
	// The next drag works as the first one did, once the compositor knows that this one is over.
	REQUIRE(f.until([&] { return !f.compositor.dragging(); }));
	const int ends = f.ends;
	f.compositor.move("source", 20, 20);
	f.compositor.press();
	f.compositor.move("source", 450, 10);
	REQUIRE(f.until([&] { return f.compositor.dragging(); }));
	f.compositor.release();
	CHECK(f.until([&] { return f.ends == ends + 1; }));
}

TEST_CASE("on Wayland a drag that leaves its window by less than a pixel still ends outside it", "[integration]")
{
	Fixture f;
	f.compositor.move("source", -0.5, 120);
	REQUIRE(f.until([&] { return f.compositor.dragging(); }));
	f.compositor.move("target", 70, 80);
	REQUIRE(f.until([&] { return f.compositor.accepted(); }));
	f.compositor.release();
	REQUIRE(f.until([&] { return f.ends == 1; }));
	CHECK(f.mouse == Rml::Vector2f(-1.0F, 120.0F));
	CHECK(f.dropped == Rml::Vector2f(70.0F, 80.0F));
}

TEST_CASE("on Wayland a drag ends with the button when the compositor ignores the request to carry it", "[integration]")
{
	Fixture f;
	f.compositor.ignoreNextDrag();
	f.compositor.move("source", 450, 120);
	REQUIRE(f.until([&] { return f.mouse == Rml::Vector2f(450.0F, 120.0F); }));
	CHECK_FALSE(f.compositor.dragging());
	CHECK(f.ends == 0);
	f.compositor.release();
	REQUIRE(f.until([&] { return f.ends == 1; }));
	CHECK_FALSE(f.dropped.has_value());
}

TEST_CASE("on Wayland each window has a handle by which the plugins' editors stay in front of it", "[integration]")
{
	Fixture f;
	CHECK(f.until([&f] { return !f.windows.exportedHandle(f.source->id()).empty(); }));
	CHECK(f.until([&f] { return !f.windows.exportedHandle(f.target->id()).empty(); }));
	CHECK(f.windows.exportedHandle(f.source->id()) != f.windows.exportedHandle(f.target->id()));
	CHECK(f.windows.exportedHandle(0).empty());
}

TEST_CASE("on Wayland a plugin editor's header belongs to a window of Kuhbeat's and outlives it", "[integration]")
{
	Fixture f;
	ui::WindowSpec spec;
	spec.size = {300, 32};
	spec.utility = true;
	spec.focusable = false;
	spec.frameLayer = true;
	const ui::WindowId header = f.windows.createWindow(spec);
	const auto owner = [&]
	{
		SDL_Window* const window = SDL_GetWindowParent(ui::SdlWindowSystem::sdlWindow(header));
		return window != nullptr ? SDL_GetWindowID(window) : ui::WindowId{0};
	};
	const ui::WindowId first = owner();
	const std::set<ui::WindowId> windows{f.source->id(), f.target->id()};
	REQUIRE(windows.count(first) == 1);
	f.shell.close(first);
	REQUIRE(ui::SdlWindowSystem::sdlWindow(header) != nullptr);
	CHECK(f.until([&] { return owner() != first && windows.count(owner()) == 1; }));
	f.windows.destroyWindow(header);
}

TEST_CASE("a Wayland compositor that goes away makes the shell quit as on a signal", "[integration]")
{
	const test::TempDir dir;
	const test::Environment runtimeDirectory{"XDG_RUNTIME_DIR", dir.path().string()};
	const test::Environment display{"WAYLAND_DISPLAY", test::Compositor::g_socket};
	std::optional<test::Compositor> compositor(std::in_place);
	const Hints hints;
	ui::SdlWindowSystem windows;
	test::NullRenderer renderer{windows};
	const ui::RmlUi rmlui{windows};
	std::optional<ui::Shell> shell(std::in_place, windows, renderer);
	ui::WindowSpec spec;
	spec.size = {400, 300};
	const ui::WindowId main = shell->open(spec).id();
	const ui::WindowId second = shell->open(spec).id();
	bool asked = false; // about unsaved changes, for SDL's own quit request
	bool saved = false;
	shell->onQuitRequest([&asked](ui::Window&) { asked = true; });
	shell->onSignalQuit([&saved](ui::Window&) { saved = true; });
	shell->step(milliseconds(0));
	// SDL frees what it asked the compositor only with the answer: the last window's has to be there before the end.
	REQUIRE(SDL_SyncWindow(SDL_GetWindowFromID(second)));
	compositor.reset();
	const auto end = std::chrono::steady_clock::now() + test::g_waitTimeout;
	while (!saved && std::chrono::steady_clock::now() < end)
		shell->step(milliseconds(10));
	CHECK(saved);
	CHECK(!asked);
	// The windows live on until the changes are saved, and what other threads post still runs.
	const int drawn = renderer.presents(main);
	bool posted = false;
	shell->post([&posted] { posted = true; });
	shell->step(std::nullopt);
	CHECK(posted);
	CHECK(renderer.presents(main) == drawn);
	shell->quit();
	// SDL asks the compositor once more for each window it closes, and never frees that without an answer. Kuhbeat
	// itself ends without closing them.
	const LeaksAllowed allowed;
	shell.reset();
}

TEST_CASE(
	"on KDE's compositor a pool clip dragged out of its window drops on the project window and nowhere else", "[ui]")
{
	if (test::Kwin::program().empty())
		SKIP("KWin isn't installed");
	const test::TempDir runtime;
	const test::TempDir settings;
	const test::Environment runtimeDirectory{"XDG_RUNTIME_DIR", runtime.path().string()};
	const test::Environment configuration{"XDG_CONFIG_HOME", settings.path().string()};
	const test::Environment cache{"XDG_CACHE_HOME", settings.path().string()};
	const test::Environment bus{"DBUS_SESSION_BUS_ADDRESS", "unix:path=" + (runtime.path() / "no-bus").string()};
	const test::Environment madeUpInput{"KWIN_WAYLAND_NO_PERMISSION_CHECKS", "1"};
	const test::Environment display{"WAYLAND_DISPLAY", test::Kwin::g_socket};
	// The project window at the top left and the pool's to the right of it, with the desktop below them.
	const ui::Point poolCorner{920, 0};
	test::Kwin kwin(1900, 1000, {{"Pool", poolCorner.x, poolCorner.y}, {"Kuhbeat", 0, 0}});
	const Hints hints;

	const test::TempDir dir;
	test::UiApp app({900, 700});
	Drags drags;
	const ui::EventDisplay& events = app.appUi().showProject();
	test::writeWav(dir.path() / "a.wav", {std::vector<float>(48000, 0.25F), 1, 48000});
	const engine::Json media = app.call("media.add", {{"path", (dir.path() / "a.wav").u8string()}}).at("media");
	const auto clip = app.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<uint64_t>();
	const auto track =
		app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
	app.call("snap.set", {{"on", false}});
	app.keys().run("window.pool", engine::Json::object(), app.main(), nullptr);
	app.appUi().docking().setFloating("pool", true);

	// The middle of an element, in its window.
	const auto middle = [&app](ui::WindowId window, const std::string& selector)
	{
		const engine::Json box = app.ui().dom(window, selector, 0).at("elements").at(0).at("box");
		return ui::Point{(box.at("x").get<int>() + (box.at("width").get<int>() / 2)),
			box.at("y").get<int>() + (box.at("height").get<int>() / 2)};
	};
	const auto pool = [&app]
	{
		const ui::Window* window = app.appUi().docking().windowOf("pool");
		return window == nullptr ? ui::WindowId{0} : window->id();
	};
	const std::string row = "#pool [value='c" + std::to_string(clip) + "'] span.used";
	REQUIRE(app.waitUntil([&] { return pool() != 0 && middle(pool(), row).y > 0; }));
	SDL_ShowWindow(ui::SdlWindowSystem::sdlWindow(app.main().id())); // UiApp's windows are hidden
	SDL_ShowWindow(ui::SdlWindowSystem::sdlWindow(pool()));
	REQUIRE(app.waitUntil([&events] { return !events.laneTracks().empty(); }));
	const engine::Json lanes = app.ui().dom(app.main().id(), "event-lanes.events", 0).at("elements").at(0).at("box");
	const ui::Point lane{lanes.at("x").get<int>() + 80, lanes.at("y").get<int>() + 20};
	const ui::Point desktop{700, 950};
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);

	const auto dragOnto = [&](ui::WindowId window, ui::Point at)
	{
		const ui::Point corner = window == pool() ? poolCorner : ui::Point{0, 0};
		// KWin tells the window under a drag only with the next move after the drag began, so the mouse trembles.
		bool aside = false;
		REQUIRE(app.waitUntil(
			[&]
			{
				aside = !aside;
				kwin.move(corner.x + at.x + (aside ? 1 : 0), corner.y + at.y);
				return drags.over == window && drags.at == Rml::Vector2f(at.x, at.y);
			}));
	};
	// Presses the mouse on the clip and drags it over the project window's lane.
	const auto dragOut = [&]
	{
		const ui::Point from = middle(pool(), row);
		REQUIRE(app.waitUntil(
			[&]
			{
				kwin.move(poolCorner.x + from.x, poolCorner.y + from.y);
				return SDL_GetMouseFocus() == ui::SdlWindowSystem::sdlWindow(pool());
			}));
		kwin.press();
		REQUIRE(app.waitUntil([] { return (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_LMASK) != 0; }));
		clock->advance(1.0); // past the drag delay, as Automation::drag does
		kwin.move(poolCorner.x + from.x + 10, poolCorner.y + from.y + 5);
		dragOnto(app.main().id(), lane);
	};
	const auto added = [&app] { return app.call("project.get").at("audioEvents"); };
	// The drag's end, and that it left the project with this many events.
	const auto ends = [&](int drag, size_t count)
	{
		REQUIRE(app.waitUntil([&] { return drags.finished == drag; }));
		REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
		CHECK(added().size() == count);
	};
	const auto drop = [&]
	{
		// KWin must know that the window takes the drag, or it drops it nowhere.
		test::Kwin::settle(static_cast<wl_display*>(SDL_GetPointerProperty(
			SDL_GetGlobalProperties(), SDL_PROP_GLOBAL_VIDEO_WAYLAND_WL_DISPLAY_POINTER, nullptr)));
		kwin.release();
	};

	dragOut();
	drop();
	ends(1, 1);
	const engine::Json event = added().at(0);
	CHECK(event.at("clip") == clip);
	CHECK(event.at("track") == track);
	const double seconds = events.view().start + (80.0 / app.main().dpRatio() * events.view().scale);
	CHECK_THAT(
		event.at("position").get<double>() / 48000.0, Catch::Matchers::WithinAbs(seconds, 1.5 * events.view().scale));

	// Back in its own window.
	dragOut();
	dragOnto(pool(), {400, 400});
	drop();
	ends(2, 1);

	// On the desktop.
	dragOut();
	REQUIRE(app.waitUntil(
		[&]
		{
			kwin.move(desktop.x, desktop.y);
			return drags.over == 0;
		}));
	drop();
	ends(3, 1);

	// Escape over the lane.
	dragOut();
	kwin.escape();
	ends(4, 1);
	kwin.release();

	// None of them keeps the next drag from working.
	dragOut();
	drop();
	ends(5, 2);
}
