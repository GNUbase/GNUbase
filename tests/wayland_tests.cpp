// SPDX-License-Identifier: GPL-3.0-or-later
// Drags between GNUbase's windows on native Wayland, where no window knows where it is: SDL's Wayland driver and the
// window system's drag-and-drop against a compositor of the tests' own (wayland/compositor.h), without a screen.
#include "testutils/fakeui.h"
#include "testutils/testutils.h"
#include "ui/rmlui.h"
#include "ui/sdlwindowsystem.h"
#include "ui/shell.h"
#include "wayland/compositor.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/EventListener.h>
#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <utility>

using namespace gnubase;
using std::chrono::milliseconds;

namespace
{
	// An environment variable for as long as a test runs.
	class Environment
	{
	public:
		Environment(const char* name, const std::string& value) : m_name(name)
		{
			if (const char* before = std::getenv(name))
				m_before = before;
			setenv(name, value.c_str(), 1);
		}
		~Environment()
		{
			if (m_before)
				setenv(m_name, m_before->c_str(), 1);
			else
				unsetenv(m_name);
		}
		Environment(const Environment&) = delete;
		Environment& operator=(const Environment&) = delete;
		Environment(Environment&&) = delete;
		Environment& operator=(Environment&&) = delete;

	private:
		const char* m_name;
		std::optional<std::string> m_before;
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
		Environment runtimeDirectory{"XDG_RUNTIME_DIR", dir.path().string()};
		Environment display{"WAYLAND_DISPLAY", test::Compositor::g_socket};
		test::Compositor compositor;
		Hints hints;
		ui::SdlWindowSystem windows;
		test::NullRenderer renderer{windows};
		ui::RmlUi rmlui{windows};
		ui::Shell shell{windows, renderer};
		ui::Window* source = nullptr;
		ui::Window* target = nullptr;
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
