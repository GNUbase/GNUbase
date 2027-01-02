// SPDX-License-Identifier: GPL-3.0-or-later
// Lua in the UI's documents (rule 8): the handlers a document registers with gnubase.on run in the app's step, and the
// windows draw what they changed without input (#715, #745).
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <string>

using namespace gnubase;

TEST_CASE("a document's Lua event handler draws what it changed in the step the event arrives in", "[ui]")
{
	test::UiApp app;
	Rml::ElementDocument& document = app.show("lua-event.rml");
	Rml::Element* resets = document.GetElementById("resets");
	REQUIRE(resets != nullptr);
	for (int i = 0; i < 10; ++i)
		app.shell().step(std::chrono::milliseconds(0)); // what opening the document changed

	// No input from here on: another client resets the meters, an event that only the document's handler takes, so
	// nothing but the handler can make the window draw.
	app.call("meter.reset");
	bool counted = false;
	uint64_t drawn = 0;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (!counted && std::chrono::steady_clock::now() < deadline)
	{
		const uint64_t frames = app.main().frames();
		app.shell().step(std::chrono::milliseconds(20));
		counted = resets->GetInnerRML() == "1";
		drawn = app.main().frames() - frames;
	}
	REQUIRE(counted);
	CHECK(drawn == 1);
}

TEST_CASE("the UI goes on stepping while a Lua handler causes its own event again", "[ui]")
{
	// As a faulty script may: every step returns after one more event and draws, and none waits for input.
	test::UiApp app;
	Rml::ElementDocument& document = app.show("lua-event.rml");
	Rml::Element* resets = document.GetElementById("resets");
	REQUIRE(resets != nullptr);
	REQUIRE_FALSE(app.lua()
			.run(R"(
		local count = 0
		gnubase.on("meter.reset", function()
			count = count + 1
			if count < 20 then gnubase.meter.reset() end
		end)
	)",
				"again")
			.has_value());
	app.call("meter.reset");
	int shown = 0;
	REQUIRE(app.waitUntil(
		[&]
		{
			const int now = std::stoi(resets->GetInnerRML());
			CHECK(now <= shown + 1);
			shown = now;
			return shown == 20;
		}));
}

TEST_CASE("a document may rebuild a control within the event that the control sends", "[ui]")
{
	// The list's onchange sends a command, whose event the document's handler gets before the command returns: it
	// builds a new list while RmlUi still goes on with the old one, which is kept until the next update. Who looks at
	// the old list through an observer pointer, as the settings window's search does, sees that it is gone at once.
	test::UiApp app;
	Rml::ElementDocument& document = app.show("lua-list.rml");
	const auto text = [&document](const char* id) { return document.GetElementById(id)->GetInnerRML(); };
	REQUIRE(text("built") == "1");
	auto* list = dynamic_cast<Rml::ElementFormControl*>(document.GetElementById("list"));
	REQUIRE(list != nullptr);
	const Rml::ObserverPtr<Rml::Element> before = list->GetObserverPtr();
	list->SetValue("b");
	CHECK(text("built") != "1");
	CHECK(document.GetElementById("list") != list);
	CHECK(before.get() == nullptr);
	const Rml::ObserverPtr<Rml::Element> kept = list->GetObserverPtr();
	CHECK(list->GetOwnerDocument() == nullptr);
	app.main().context().Update();
	CHECK(kept.get() == nullptr);
}
