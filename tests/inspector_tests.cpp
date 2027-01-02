// SPDX-License-Identifier: GPL-3.0-or-later
// The info line and the inspector (#89, docs/features/inspector.md) in the app's project window, driven with
// ui::Automation as MCP's UI tools drive them: the info line shows the first selected event or part and its edits
// change every selected one, as one undo step; the inspector shows the selected track's basics, routing, inserts and
// notepad, and its controls change the track's channel.
#include "testutils/commandholds.h"
#include "testutils/moviefiles.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "uiapp.h"

#include "engine/engine.h"
#include "engine/midi/modifiers.h"
#include "engine/time/tempomap.h"
#include "platform/hosttime.h"
#include "platform/log.h"
#include "platform/midi/dummyport.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/markers.h"
#include "ui/rmlui.h"
#include "ui/tracklist.h"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementText.h>
#include <RmlUi/Core/ElementUtilities.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;

	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	Json element(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		REQUIRE(found.size() == 1);
		return found[0];
	}

	bool hasClass(test::UiApp& app, const std::string& selector, const std::string& name)
	{
		const Json classes = element(app, selector).value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), name) != classes.end();
	}

	std::string attribute(test::UiApp& app, const std::string& selector, const std::string& name)
	{
		const Json attributes = element(app, selector).value("attributes", Json::object());
		return attributes.contains(name) ? attributes.at(name).get<std::string>() : std::string();
	}

	// The one Rml element the selector matches, in any of the context's documents.
	Rml::Element* findElement(test::UiApp& app, const std::string& selector)
	{
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (Rml::Element* found = context.GetDocument(i)->QuerySelector(selector))
				return found;
		return nullptr;
	}

	// Checks that a toggle button's text label lies inside the button: the text node has no box of its own, so its line
	// starts at the text's absolute offset and is as wide as the font draws it.
	void checkLabelFits(test::UiApp& app, const std::string& selector, const std::string& label)
	{
		Rml::Element* button = findElement(app, selector);
		REQUIRE(button != nullptr);
		auto* text = dynamic_cast<Rml::ElementText*>(button->GetChild(0));
		REQUIRE(text != nullptr);
		CHECK(text->GetText() == label);
		const auto textWidth = static_cast<float>(Rml::ElementUtilities::GetStringWidth(button, text->GetText()));
		const Rml::Vector2f buttonOffset = button->GetAbsoluteOffset(Rml::BoxArea::Border);
		const Rml::Vector2f buttonSize = button->GetBox().GetSize(Rml::BoxArea::Border);
		const Rml::Vector2f textOffset = text->GetAbsoluteOffset(Rml::BoxArea::Border);
		CHECK(textOffset.x >= buttonOffset.x - 0.5F);
		CHECK(textOffset.x + textWidth <= buttonOffset.x + buttonSize.x + 0.5F);
	}

	// The project window at a dp ratio of 1 with the info line and the inspector shown.
	struct Window
	{
		explicit Window(int width = 1200, std::vector<std::unique_ptr<midi::Backend>> backends = midi::makeBackends(),
			int height = 600)
			: app{{width, height}, std::move(backends)}, display(app.appUi().showProject()),
			  list(*app.appUi().trackList())
		{
			app.setDpRatio(1.0F);
			app.appUi().docking().setVisible("project", "infoLine", true);
			app.appUi().docking().open("inspector");
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			return app.call(command, parameters);
		}

		uint64_t addTrack(const Json& parameters)
		{
			return call("track.add", parameters).at("track").at("id").get<uint64_t>();
		}

		uint64_t addPart(uint64_t track, int64_t position, int64_t length, const std::string& name)
		{
			return call("midiPart.add", {{"track", track}, {"position", position}, {"length", length}, {"name", name}})
				.at("part")
				.at("id")
				.get<uint64_t>();
		}

		// The object with that id in a list of the project.
		Json find(const char* list, uint64_t id)
		{
			const Json objects = call("project.get").at(list);
			const auto found = std::find_if(
				objects.begin(), objects.end(), [id](const Json& object) { return object.at("id") == id; });
			REQUIRE(found != objects.end());
			return *found;
		}

		Json part(uint64_t id) { return find("midiParts", id); }
		Json channel(uint64_t track) { return find("channels", find("tracks", track).at("channel").get<uint64_t>()); }

		void click(const std::string& selector, ui::MouseButton button = ui::MouseButton::Left, int count = 1)
		{
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, button, count, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void showAudioSends()
		{
			for (const char* section : {"basics", "routing"})
			{
				const std::string selector = std::string(".inspector [section=") + section + "]";
				if (!hasClass(app, selector, "collapsed"))
					click(selector + " .section-header");
				REQUIRE(hasClass(app, selector, "collapsed"));
			}
			if (hasClass(app, ".inspector [section=sends]", "collapsed"))
				click(".inspector [section=sends] .section-header");
			REQUIRE(!hasClass(app, ".inspector [section=sends]", "collapsed"));
		}

		// Double-clicks a display or value field, types into it and presses Enter, or keys such as Ctrl+Enter; empty
		// text empties the field with Delete, which its text field reports as typing.
		void type(const std::string& selector, const std::string& text, const std::string& enter = "Enter")
		{
			click(selector, ui::MouseButton::Left, 2);
			app.ui().key(std::nullopt, "Mod+A");
			if (text.empty())
				app.ui().key(std::nullopt, "Delete");
			else
				app.ui().text(std::nullopt, text);
			app.ui().key(std::nullopt, enter);
			app.shell().step(std::chrono::milliseconds(0));
		}

		bool shows(const std::string& selector, const std::string& value)
		{
			return app.waitUntil([&] { return attribute(app, selector, "value") == value; });
		}
		void choose(
			const std::string& selector, const std::string& value, const std::vector<std::string>& modifiers = {})
		{
			const Json options = test::selectOptions(app, selector);
			const auto found = std::find_if(
				options.begin(), options.end(), [&](const Json& option) { return option.at("value") == value; });
			REQUIRE(found != options.end());
			const int index = static_cast<int>(std::distance(options.begin(), found));
			click(selector);
			app.screenshot("midi-routing-choice", {200, 200});
			Rml::Element* option = nullptr;
			Rml::Context& context = app.main().context();
			for (int i = 0; i < context.GetNumDocuments(); ++i)
				if (auto* select =
						dynamic_cast<Rml::ElementFormControlSelect*>(context.GetDocument(i)->QuerySelector(selector)))
					option = select->GetOption(index);
			REQUIRE(option != nullptr);
			const Rml::Vector2f at = option->GetAbsoluteOffset(Rml::BoxArea::Border) +
				(option->GetBox().GetSize(Rml::BoxArea::Border) / 2.0F);
			app.ui().click(std::nullopt,
				{"", 0, ui::Point{static_cast<int>(std::lround(at.x)), static_cast<int>(std::lround(at.y))}},
				ui::MouseButton::Left, 1, modifiers);
		}

		int64_t historyPosition() { return call("history.get").at("position").get<int64_t>(); }

		test::UiApp app;
		ui::EventDisplay& display;
		ui::TrackList& list;
	};
}

namespace
{
	void checkInspectorAudioSends(int height)
	{
		CAPTURE(height);
		Window window(1024, midi::makeBackends(), height);
		const uint64_t audio = window.addTrack({{"type", "group"}, {"name", "Source"}});
		const uint64_t effect = window.addTrack({{"type", "effect"}, {"name", "Return <FX>"}, {"format", "5.1"}});
		const Json effectChannel = window.channel(effect).at("id");
		const Json child =
			window.call("bus.add", {{"parent", effectChannel}, {"name", "Rear"}, {"parentChannels", {4, 5}}})
				.at("bus")
				.at("id");
		window.list.select({audio});
		REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Source"));
		REQUIRE(elements(window.app, ".inspector [section=sends] .audio-send").size() == 16);
		window.showAudioSends();
		const std::string destination = ".inspector select[control=send-1-destination]";
		const Json choices = test::selectOptions(window.app, destination);
		CHECK(std::any_of(choices.begin(), choices.end(), [&child](const Json& option)
			{ return option.at("value") == child.dump() && option.at("text") == "Return <FX> / Rear"; }));
		window.choose(destination, child.dump());
		REQUIRE(
			window.app.waitUntil([&] { return window.channel(audio).at("sends").at(0).at("destination") == child; }));
		window.click(".inspector button[control=send-1-on]");
		REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("sends").at(0).at("on") == true; }));
		window.click(destination, ui::MouseButton::Right);
		REQUIRE(
			window.app.waitUntil([&] { return element(window.app, "#inspector-send-menu").at("visible") == true; }));
		// The menu names an explicit position, even if another client changes it while the menu stays open.
		window.call("channel.set",
			{{"channel", window.channel(audio).at("id")}, {"sends", {{{"send", 1}, {"preFader", true}}}}});
		REQUIRE(window.app.waitUntil(
			[&]
			{
				return element(window.app, ".inspector button[control=send-1-preFader]")
					.at("attributes")
					.contains("checked");
			}));
		window.click("#inspector-send-menu .send-pre");
		REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("sends").at(0).at("preFader") == true; }));
		window.call("history.undo");
		REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("sends").at(0).at("preFader") == false; }));
		window.call("settings.set", {{"key", "audio.defaultSendLevel"}, {"value", -72}});
		const std::string level = ".inspector valuefield[control=send-1-level]";
		CHECK(attribute(window.app, level, "min") == "-144");
		window.call("project.set", {{"maxVolume", 12.0}});
		REQUIRE(window.app.waitUntil([&] { return attribute(window.app, level, "max") == "12"; }));
		REQUIRE(window.app.waitUntil([&] { return attribute(window.app, level, "default") == "-72"; }));
		window.app.ui().click(std::nullopt, {level, 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
		// A second press on the field within the double-click time is a double click, which edits it as text, and a
		// field that is edited can't be dragged: a click elsewhere, as a user would make, ends the click series first.
		// (In a debug build the steps in between take longer than that, so the drag worked there.)
		window.app.ui().click(
			std::nullopt, {".inspector textdisplay.inspector-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("sends").at(0).at("level") == -72; }));
		window.call(
			"channel.set", {{"channel", window.channel(audio).at("id")}, {"sends", {{{"send", 1}, {"level", -12}}}}});
		REQUIRE(window.shows(level, "-12"));
		window.showAudioSends();
		// LateDrag uses the control's current coordinates; unlike an automation click, it does not scroll to it.
		window.app.ui().move(std::nullopt, {level, 0, std::nullopt});
		const int64_t history = window.historyPosition();
		const uint64_t reads = window.display.answers();
		test::LateDrag drag(window.app, std::nullopt, level);
		const double changed = drag.move(15, 1);
		drag.release();
		REQUIRE(changed < -12.0);
		REQUIRE(window.app.waitUntil([&]
			{ return window.channel(audio).at("sends").at(0).at("level") == Catch::Approx(changed).margin(1e-5); }));
		CHECK(window.historyPosition() == history + 1);
		CHECK(window.display.answers() == reads);
		window.call("channel.set",
			{{"channel", window.channel(audio).at("id")}, {"sends", {{{"send", 1}, {"destination", 0}}}}});
		window.call("channel.set", {{"channel", effectChannel}, {"output", window.channel(audio).at("id")}});
		REQUIRE(window.app.waitUntil([&] { return test::selectOptions(window.app, destination).size() == 2; }));
		const uint64_t midi = window.addTrack({{"type", "midi"}, {"name", "MIDI"}});
		window.list.select({midi});
		REQUIRE(window.shows(".inspector textdisplay.inspector-name", "MIDI"));
		CHECK(hasClass(window.app, ".inspector [section=sends]", "unavailable"));
		const uint64_t folder = window.addTrack({{"type", "folder"}, {"name", "Folder"}, {"groupChannel", true}});
		window.list.select({folder});
		REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Folder"));
		CHECK(!hasClass(window.app, ".inspector [section=sends]", "unavailable"));
		window.list.select({audio});
		REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Source"));
		const Json folderChoices = test::selectOptions(window.app, destination);
		const std::string folderChannel = window.channel(folder).at("id").dump();
		CHECK(std::any_of(folderChoices.begin(), folderChoices.end(),
			[&folderChannel](const Json& option) { return option.at("value") == folderChannel; }));
	}
}

TEST_CASE("the inspector audio sends edit routing and levels and offer a send context menu: height 600", "[ui]")
{
	checkInspectorAudioSends(600);
}

TEST_CASE("the inspector audio sends edit routing and levels and offer a send context menu: height 684", "[ui]")
{
	checkInspectorAudioSends(684);
}

TEST_CASE("the project window builds its inspector and mixer without malformed markup", "[ui]")
{
	const test::TempDir dir;
	const auto file = dir.path() / "project-markup.log";
	{
		const logging::Session session(file);
		Window window;
		const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Audio"}});
		window.list.select({audio});
		REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Audio"));
		REQUIRE(window.app.waitUntil(
			[&] { return elements(window.app, ".inspector [section=sends] .audio-send").size() == 16; }));
	}
	const std::string log = test::readText(file);
	INFO(log);
	CHECK(log.find("XML parse error") == std::string::npos);
	CHECK(log.find("mismatched") == std::string::npos);
}

TEST_CASE("the inspector's send list offers plugins with side-chaining on (#74)", "[ui]")
{
	Window window;
	const uint64_t kick = window.addTrack({{"type", "audio"}, {"name", "Kick"}});
	const uint64_t bass = window.addTrack({{"type", "audio"}, {"name", "Bass"}});
	const Json slot =
		window.call("plugin.insert", {{"channel", window.channel(bass).at("id")}, {"plugin", "builtin:compressor"}})
			.at("slot")
			.at("id");
	window.call(
		"plugin.set", {{"slot", slot}, {"sideChain", Json::array({{{"channel", window.channel(kick).at("id")}}})}});
	const std::string destination = ".inspector select[control=send-1-destination]";
	const auto offered = [&]
	{
		const Json choices = test::selectOptions(window.app, destination);
		return std::any_of(choices.begin(), choices.end(),
			[&slot](const Json& option)
			{
				const std::string text = option.at("text").get<std::string>();
				return option.at("value") == slot.dump() && text.find("Bass / ") == 0 &&
					text.find(" Side-Chain") != std::string::npos;
			});
	};
	window.list.select({kick});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Kick"));
	window.showAudioSends();
	REQUIRE(window.app.waitUntil(offered));
	window.choose(destination, slot.dump());
	REQUIRE(window.app.waitUntil([&] { return window.channel(kick).at("sends").at(0).at("destination") == slot; }));
	// The plugin's own channel can't send into it.
	window.list.select({bass});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Bass"));
	window.showAudioSends();
	CHECK(!offered());
}

TEST_CASE("the inspector send context menu adds an effect for the selected tracks", "[ui]")
{
	const bool menu = GENERATE(false, true);
	Window window;
	const uint64_t first = window.addTrack({{"type", "audio"}, {"name", "First"}});
	const uint64_t second = window.addTrack({{"type", "group"}, {"name", "Second"}});
	window.list.select({first, second});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "First"));
	REQUIRE(elements(window.app, ".inspector [section=sends] .audio-send").size() == 16);
	window.showAudioSends();
	if (menu)
	{
		window.click(".inspector select[control=send-1-destination]", ui::MouseButton::Right);
		window.click("#inspector-send-menu .send-add-effect");
	}
	else
	{
		window.choose(".inspector select[control=send-1-destination]", "add");
	}
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, "#add-track-dialog").size() == 1; }));
	window.click("#add-track-confirm");
	REQUIRE(window.app.waitUntil([&] { return window.channel(first).at("sends").at(0).at("destination") != 0; }));
	CHECK(window.channel(second).at("sends").at(0).at("destination") ==
		window.channel(first).at("sends").at(0).at("destination"));
	window.call("history.undo");
	CHECK(window.channel(first).at("sends").at(0).at("destination") == 0);
	CHECK(window.channel(second).at("sends").at(0).at("destination") == 0);
}

TEST_CASE("the info line shows the first selected part, and its edits change every selected one, undoably", "[ui]")
{
	Window window;
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t first = window.addPart(midi, 4 * g_quarter, 4 * g_quarter, "Intro");
	const uint64_t second = window.addPart(midi, 12 * g_quarter, 8 * g_quarter, "Verse");
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 2; }));

	// Nothing selected: the info line says so.
	CHECK(hasClass(window.app, "#info-line", "empty"));
	window.display.select({first});
	REQUIRE(window.shows("#info-line textdisplay[field=start]", "0002.01.01.000"));
	CHECK_FALSE(hasClass(window.app, "#info-line", "empty"));
	CHECK_FALSE(hasClass(window.app, "#info-line", "multiple"));
	CHECK(attribute(window.app, "#info-line textdisplay[field=name]", "value") == "Intro");
	CHECK(attribute(window.app, "#info-line textdisplay[field=end]", "value") == "0003.01.01.000");
	CHECK(attribute(window.app, "#info-line textdisplay[field=length]", "value") == "0001.00.00.000");
	// Parts have no volume.
	CHECK(hasClass(window.app, "#info-line [info-field=volume]", "unavailable"));

	// Two selected: the first one shows, and a new start moves both by as much, as one undo step.
	window.display.select({second, first});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#info-line", "multiple"); }));
	CHECK(attribute(window.app, "#info-line textdisplay[field=name]", "value") == "Intro");
	window.type("#info-line textdisplay[field=start]", "3.1.1.0");
	REQUIRE(window.app.waitUntil([&] { return window.part(first).at("position") == 8 * g_quarter; }));
	CHECK(window.part(second).at("position") == 16 * g_quarter);
	REQUIRE(window.shows("#info-line textdisplay[field=start]", "0003.01.01.000"));
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return window.part(first).at("position") == 4 * g_quarter; }));
	CHECK(window.part(second).at("position") == 12 * g_quarter);

	// A length relative to the current ones, and with Ctrl the same length for all.
	REQUIRE(window.shows("#info-line textdisplay[field=length]", "0001.00.00.000"));
	window.type("#info-line textdisplay[field=length]", "2.0.0.0");
	REQUIRE(window.app.waitUntil([&] { return window.part(first).at("length") == 8 * g_quarter; }));
	CHECK(window.part(second).at("length") == 12 * g_quarter);
	REQUIRE(window.shows("#info-line textdisplay[field=length]", "0002.00.00.000"));
	window.type("#info-line textdisplay[field=length]", "1.0.0.0", "Ctrl+Enter");
	REQUIRE(window.app.waitUntil([&] { return window.part(second).at("length") == 4 * g_quarter; }));
	CHECK(window.part(first).at("length") == 4 * g_quarter);
	// The end, relative too.
	REQUIRE(window.shows("#info-line textdisplay[field=end]", "0003.01.01.000"));
	window.type("#info-line textdisplay[field=end]", "3.3.1.0");
	REQUIRE(window.app.waitUntil([&] { return window.part(first).at("length") == 6 * g_quarter; }));
	CHECK(window.part(second).at("length") == 6 * g_quarter);

	// The name, mute and lock go to every selected part.
	window.type("#info-line textdisplay[field=name]", "Chorus");
	REQUIRE(window.app.waitUntil([&] { return window.part(second).at("name") == "Chorus"; }));
	CHECK(window.part(first).at("name") == "Chorus");
	window.click("#info-line button[field=mute]");
	REQUIRE(window.app.waitUntil([&] { return window.part(second).at("mute") == true; }));
	CHECK(window.part(first).at("mute") == true);
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#info-line button[field=mute]", "checked"); }));
	window.click("#info-line button[field=lock]");
	REQUIRE(window.app.waitUntil([&] { return window.part(first).at("lock") == true; }));
	CHECK(window.part(second).at("lock") == true);

	// Changes from another client show.
	window.call("midiPart.set", {{"part", first}, {"name", "Bridge"}});
	CHECK(window.shows("#info-line textdisplay[field=name]", "Bridge"));
	window.display.select({});
	CHECK(window.app.waitUntil([&] { return hasClass(window.app, "#info-line", "empty"); }));
}

TEST_CASE("the info line renames audio parts, with the MIDI parts selected with them", "[ui]")
{
	Window window;
	const test::TempDir dir;
	test::Audio audio;
	audio.samples.assign(48000, 0.0F);
	const auto file = dir.path() / "silence.wav";
	test::writeWav(file, audio);
	const uint64_t track = window.addTrack({{"type", "audio"}, {"channels", 1}});
	const auto media = window.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
	const auto clip = window.call("clip.add", {{"media", media}}).at("clip").at("id");
	const auto event =
		window.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"length", 24000}})
			.at("event")
			.at("id");
	const auto part = window.call("event.toPart", {{"events", {event}}}).at("events")[0].get<uint64_t>();
	const uint64_t midi = window.addPart(window.addTrack({{"type", "midi"}}), 0, 4 * g_quarter, "Keys");
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("audioParts").size() == 1; }));

	window.display.select({part, midi});
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, "#info-line", "empty"); }));
	window.type("#info-line textdisplay[field=name]", "Verse");
	REQUIRE(window.app.waitUntil([&] { return window.find("audioParts", part).at("name") == "Verse"; }));
	CHECK(window.part(midi).at("name") == "Verse");
	// One undo step for both.
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return window.part(midi).at("name") == "Keys"; }));
	CHECK(window.find("audioParts", part).at("name") != "Verse");
}

TEST_CASE("the info line's Invert Phase field inverts the selected audio events, as one undo step", "[ui]")
{
	// Reference manual pp. 72, 276-277 (#2178).
	Window window;
	const test::TempDir dir;
	test::Audio audio;
	audio.samples.assign(48000, 0.25F);
	const auto file = dir.path() / "tone.wav";
	test::writeWav(file, audio);
	const uint64_t track = window.addTrack({{"type", "audio"}, {"channels", 1}, {"timeBase", "linear"}});
	const auto media = window.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
	const auto clip = window.call("clip.add", {{"media", media}}).at("clip").at("id");
	const auto addEvent = [&](int64_t position)
	{
		return window
			.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", position}, {"length", 12000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t first = addEvent(0);
	const uint64_t second = addEvent(24000);
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("audioEvents").size() == 2; }));

	// A MIDI part has no phase: the field is unavailable for it.
	const uint64_t midi = window.addPart(window.addTrack({{"type", "midi"}}), 0, 4 * g_quarter, "Keys");
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 1; }));
	window.display.select({midi});
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, "#info-line", "empty"); }));
	CHECK(hasClass(window.app, "#info-line [info-field=invertPhase]", "unavailable"));

	// Two audio events: the field shows the first one's phase, and a click inverts both, in one undo step.
	window.display.select({first, second});
	REQUIRE(window.app.waitUntil(
		[&] { return !hasClass(window.app, "#info-line [info-field=invertPhase]", "unavailable"); }));
	CHECK_FALSE(hasClass(window.app, "#info-line button[field=invertPhase]", "checked"));
	window.click("#info-line button[field=invertPhase]");
	REQUIRE(window.app.waitUntil([&] { return window.find("audioEvents", second).at("invertPhase") == true; }));
	CHECK(window.find("audioEvents", first).at("invertPhase") == true);
	REQUIRE(
		window.app.waitUntil([&] { return hasClass(window.app, "#info-line button[field=invertPhase]", "checked"); }));
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return window.find("audioEvents", first).at("invertPhase") == false; }));
	REQUIRE(
		window.app.waitUntil([&] { return !hasClass(window.app, "#info-line button[field=invertPhase]", "checked"); }));
}

TEST_CASE("the info line edits only the audio events of a selection that has a video event too", "[ui]")
{
	Window window;
	const test::TempDir dir;
	test::Audio audio;
	audio.samples.assign(48000, 0.25F);
	const auto file = dir.path() / "tone.wav";
	test::writeWav(file, audio);
	const uint64_t track = window.addTrack({{"type", "audio"}, {"channels", 1}, {"timeBase", "linear"}});
	const auto media = window.call("media.add", {{"path", file.u8string()}}).at("media").at("id");
	const auto clip = window.call("clip.add", {{"media", media}}).at("clip").at("id");
	const uint64_t event =
		window.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"length", 12000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	const auto avi = dir.path() / "clip.avi";
	test::writeBytes(avi, test::makeAvi(320, 240, 1, 25, 100));
	const uint64_t videoTrack = window.addTrack({{"type", "video"}, {"timeBase", "linear"}});
	const auto videoMedia = window.call("media.add", {{"path", avi.u8string()}}).at("media").at("id");
	const uint64_t video = window
							   .call("videoEvent.add",
								   {{"media", videoMedia}, {"track", videoTrack}, {"position", 48000}, {"end", 144000}})
							   .at("event")
							   .at("id")
							   .get<uint64_t>();
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json project = window.display.project();
			return !project.value("audioEvents", Json::array()).empty() &&
				!project.value("videoEvents", Json::array()).empty();
		}));
	const auto videoEvent = [&window, video] { return window.find("videoEvents", video); };

	// A video event alone: name, mute and phase are unavailable, lock is available.
	window.display.select({video});
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, "#info-line", "empty"); }));
	CHECK(hasClass(window.app, "#info-line [info-field=name]", "unavailable"));
	CHECK(hasClass(window.app, "#info-line [info-field=mute]", "unavailable"));
	CHECK(hasClass(window.app, "#info-line [info-field=invertPhase]", "unavailable"));
	CHECK_FALSE(hasClass(window.app, "#info-line [info-field=lock]", "unavailable"));

	// With an audio event selected too, the first by start: name, mute and invert phase edit the audio event only.
	window.display.select({event, video});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#info-line", "multiple"); }));
	CHECK_FALSE(hasClass(window.app, "#info-line [info-field=name]", "unavailable"));
	window.type("#info-line textdisplay[field=name]", "Lead");
	REQUIRE(window.app.waitUntil([&] { return window.find("audioEvents", event).at("name") == "Lead"; }));
	CHECK(videoEvent().at("offset") == 0);
	window.click("#info-line button[field=mute]");
	REQUIRE(window.app.waitUntil([&] { return window.find("audioEvents", event).at("mute") == true; }));
	CHECK(videoEvent().at("lock") == false);
	window.click("#info-line button[field=invertPhase]");
	REQUIRE(window.app.waitUntil([&] { return window.find("audioEvents", event).at("invertPhase") == true; }));
	CHECK(videoEvent().at("position") == 48000);
	CHECK(videoEvent().at("end") == 144000);
	CHECK(videoEvent().at("offset") == 0);
}

TEST_CASE("the info line shows the note an in-place editor has selected, and edits it", "[ui]")
{
	// Reference manual p. 1259: the same information the key editor's info line shows, and its value editing
	// (p. 1140): relative to the first note, with Ctrl+Enter the same value for all.
	Window window;
	window.app.setDpRatio(0.8F); // the info line's last fields fit CI's 1024 pixels
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t part = window.addPart(midi, 0, 4 * g_quarter, "Keys");
	const Json added = window.call("note.add",
		{{"part", part},
			{"notes",
				{{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", 2 * g_quarter}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5},
						{"channel", 3}, {"releaseVelocity", 0.25}}}}});
	REQUIRE(window.app.waitUntil([&] { return window.part(part).at("notes").size() == 2; }));
	const uint64_t first = added.at("notes").at(0).at("id").get<uint64_t>();
	const uint64_t second = added.at("notes").at(1).at("id").get<uint64_t>();
	const auto noteOf = [&](uint64_t id)
	{
		const Json shown = window.part(part); // the temporary must outlive the loop over its notes
		for (const Json& note : shown.at("notes"))
			if (note.at("id") == id)
				return note;
		return Json(nullptr);
	};
	const std::string editor = "inPlace:" + std::to_string(midi);
	const auto select = [&](const Json& notes)
	{ window.call("editor.set", {{"editor", editor}, {"selection", notes}}); };
	window.call("editor.inPlace", {{"tracks", {midi}}, {"open", true}});
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("editor.get", {{"editor", editor}}).value("open", false) == true; }));

	// One note selected: the info line shows it as the key editor's info line does; the other fields are
	// unavailable.
	select(Json::array({{{"part", part}, {"note", first}}}));
	REQUIRE(window.shows("#info-line textdisplay[field=start]", "0001.02.01.000"));
	CHECK_FALSE(hasClass(window.app, "#info-line", "empty"));
	CHECK(attribute(window.app, "#info-line textdisplay[field=end]", "value") == "0001.03.01.000");
	CHECK(attribute(window.app, "#info-line textdisplay[field=length]", "value") == "0000.01.00.000");
	CHECK(attribute(window.app, "#info-line textdisplay[field=pitch]", "value") == "C3");
	CHECK(attribute(window.app, "#info-line valuefield[field=velocity]", "value") == "64");
	CHECK(attribute(window.app, "#info-line textdisplay[field=releaseVelocity]", "value") == "64");
	CHECK(attribute(window.app, "#info-line textdisplay[field=channel]", "value") == "1");
	CHECK(hasClass(window.app, "#info-line [info-field=name]", "unavailable"));
	CHECK(hasClass(window.app, "#info-line [info-field=volume]", "unavailable"));
	CHECK(hasClass(window.app, "#info-line [info-field=mute]", "unavailable"));
	CHECK(hasClass(window.app, "#info-line [info-field=transpose]", "unavailable"));
	CHECK(hasClass(window.app, "#info-line [info-field=rootKey]", "unavailable"));

	// Two notes: the one that starts first shows, in the multiple color.
	select(Json::array({{{"part", part}, {"note", second}}, {{"part", part}, {"note", first}}}));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#info-line", "multiple"); }));
	CHECK(attribute(window.app, "#info-line textdisplay[field=pitch]", "value") == "C3");
	const auto steps = window.historyPosition();

	// A pitch typed moves both notes by as much, as one undo step; with Ctrl+Enter both get the value typed.
	window.type("#info-line textdisplay[field=pitch]", "D3");
	REQUIRE(window.app.waitUntil([&] { return noteOf(first).at("pitch") == 62; }));
	CHECK(noteOf(second).at("pitch") == 66);
	CHECK(window.historyPosition() == steps + 1);
	REQUIRE(window.shows("#info-line textdisplay[field=pitch]", "D3"));
	window.type("#info-line textdisplay[field=pitch]", "C3", "Ctrl+Enter");
	REQUIRE(window.app.waitUntil([&] { return noteOf(second).at("pitch") == 60; }));
	CHECK(noteOf(first).at("pitch") == 60);

	// A velocity typed moves both by as much; a channel is set for all; a start moves both.
	window.type("#info-line valuefield[field=velocity]", "100");
	REQUIRE(window.app.waitUntil([&] { return noteOf(first).at("velocity").get<double>() > 0.78; }));
	CHECK(noteOf(second).at("velocity").get<double>() == noteOf(first).at("velocity").get<double>());
	REQUIRE(window.shows("#info-line valuefield[field=velocity]", "100"));
	window.type("#info-line textdisplay[field=channel]", "5");
	REQUIRE(window.app.waitUntil([&] { return noteOf(first).at("channel") == 4; }));
	CHECK(noteOf(second).at("channel") == 4);
	window.type("#info-line textdisplay[field=start]", "1.3.1.0");
	REQUIRE(window.app.waitUntil([&] { return noteOf(first).at("position") == 2 * g_quarter; }));
	CHECK(noteOf(second).at("position") == 3 * g_quarter);
	REQUIRE(window.shows("#info-line textdisplay[field=start]", "0001.03.01.000"));

	// Undo takes the last edit back.
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return noteOf(first).at("position") == g_quarter; }));

	// A part selected in the project window wins; the editor's next selection change shows its notes again,
	// and an empty one leaves the part.
	window.display.select({part});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Keys"));
	select(Json::array({{{"part", part}, {"note", first}}}));
	REQUIRE(window.shows("#info-line textdisplay[field=pitch]", "C3"));
	select(Json::array());
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Keys"));

	// The in-place editor's own ruler time format (editor.set timeFormat, pp. 1132, 1199): the info line shows
	// and takes the times in it, here seconds at 120 BPM, a quarter half a second.
	select(Json::array({{{"part", part}, {"note", first}}}));
	REQUIRE(window.shows("#info-line textdisplay[field=pitch]", "C3"));
	window.call("editor.set", {{"editor", editor}, {"timeFormat", "seconds"}});
	REQUIRE(window.shows("#info-line textdisplay[field=start]", "0:00:00.500"));
	CHECK(attribute(window.app, "#info-line textdisplay[field=end]", "value") == "0:00:01.000");
	CHECK(attribute(window.app, "#info-line textdisplay[field=length]", "value") == "0:00:00.500");
	window.type("#info-line textdisplay[field=start]", "0:00:01.000");
	REQUIRE(window.app.waitUntil([&] { return noteOf(first).at("position") == 2 * g_quarter; }));
	REQUIRE(window.shows("#info-line textdisplay[field=start]", "0:00:01.000"));
	window.call("editor.set", {{"editor", editor}, {"timeFormat", "project"}});
	REQUIRE(window.shows("#info-line textdisplay[field=start]", "0001.03.01.000"));

	// The editor closing ends its notes; a new selection shows them again.
	select(Json::array({{{"part", part}, {"note", first}}}));
	REQUIRE(window.shows("#info-line textdisplay[field=pitch]", "C3"));
	window.call("editor.inPlace", {{"tracks", {midi}}, {"open", false}});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Keys"));
}

TEST_CASE("the info line's Articulations field shows and edits an in-place editor's notes' attributes", "[ui]")
{
	// #3381, p. 1290: the Articulations field the key editor's info line has, on the project window's info line for an
	// in-place editor's notes: the first note's attributes, typed for every selected note, with its track's map's
	// attributes in the field's pop-up menu, and a warning sign for names the map doesn't have (p. 1291).
	Window window;
	window.app.setDpRatio(0.8F); // the info line's last fields fit CI's 1024 pixels
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t part = window.addPart(midi, 0, 4 * g_quarter, "Keys");
	const Json map = window
						 .call("articulationMap.add",
							 {{"name", "Strings"}, {"groups", {"Length"}},
								 {"articulations",
									 {{{"name", "Legato"}, {"type", "attribute"}, {"group", 0}},
										 {{"name", "Spiccato"}, {"type", "attribute"}, {"group", 0}}}}})
						 .at("map")
						 .at("id");
	window.call("track.set", {{"track", midi}, {"articulationMap", map}});
	const Json added = window.call("note.add",
		{{"part", part},
			{"notes",
				{{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", 2 * g_quarter}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}}}});
	const uint64_t first = added.at("notes").at(0).at("id").get<uint64_t>();
	const uint64_t second = added.at("notes").at(1).at("id").get<uint64_t>();
	const auto attributesOf = [&](uint64_t id)
	{
		const Json shown = window.part(part); // the temporary must outlive the loop over its notes
		for (const Json& note : shown.at("notes"))
			if (note.at("id") == id)
				return note.value("articulations", Json::array());
		return Json::array();
	};
	const std::string editor = "inPlace:" + std::to_string(midi);
	window.call("editor.inPlace", {{"tracks", {midi}}, {"open", true}});
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("editor.get", {{"editor", editor}}).value("open", false) == true; }));

	// The first note's attributes: none yet, and the field shows for an in-place editor's notes.
	window.call("editor.set", {{"editor", editor}, {"selection", Json::array({{{"part", part}, {"note", first}}})}});
	REQUIRE(window.shows("#info-line textdisplay[field=articulations]", ""));
	CHECK_FALSE(hasClass(window.app, "#info-line [info-field=articulations]", "unavailable"));
	CHECK_FALSE(hasClass(window.app, "#info-line [info-field=articulations]", "unknown"));
	CHECK(hasClass(window.app, "#info-line [info-field=pitch]", "unavailable") == false);

	// Typed, the attributes go to every selected note, as one undo step; an unknown name warns.
	window.call("editor.set",
		{{"editor", editor},
			{"selection", Json::array({{{"part", part}, {"note", second}}, {{"part", part}, {"note", first}}})}});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#info-line", "multiple"); }));
	const auto steps = window.historyPosition();
	window.type("#info-line textdisplay[field=articulations]", "Legato");
	REQUIRE(window.app.waitUntil([&] { return attributesOf(first).size() == 1 && attributesOf(second).size() == 1; }));
	CHECK(attributesOf(first).at(0) == "Legato");
	CHECK(attributesOf(second).at(0) == "Legato");
	CHECK(window.historyPosition() == steps + 1);
	REQUIRE(window.shows("#info-line textdisplay[field=articulations]", "Legato"));
	CHECK_FALSE(hasClass(window.app, "#info-line [info-field=articulations]", "unknown"));
	window.type("#info-line textdisplay[field=articulations]", "Legato, Unknown");
	REQUIRE(window.app.waitUntil([&] { return attributesOf(first).size() == 2; }));
	REQUIRE(
		window.app.waitUntil([&] { return hasClass(window.app, "#info-line [info-field=articulations]", "unknown"); }));

	// The field's pop-up menu lists the track's map's attributes, the note's checked: one chosen replaces its group's,
	// and a second click on it takes it away again.
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return attributesOf(first).size() == 1; }));
	window.click("#info-line button.articulation-menu");
	const std::string spiccato = "#info-line-articulations-menu menuitem[articulation=Spiccato]";
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json found = elements(window.app, spiccato);
			return !found.empty() && found.at(0).at("visible") == true;
		}));
	window.click(spiccato);
	REQUIRE(window.app.waitUntil([&] { return attributesOf(first).size() == 1 && attributesOf(second).size() == 1; }));
	CHECK(attributesOf(first).at(0) == "Spiccato");
	CHECK(attributesOf(second).at(0) == "Spiccato");

	// An empty field takes the attributes away.
	window.type("#info-line textdisplay[field=articulations]", "");
	REQUIRE(window.app.waitUntil([&] { return attributesOf(first).empty() && attributesOf(second).empty(); }));

	// A part selected instead hides the field, as the notes' other fields.
	window.display.select({part});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Keys"));
	CHECK(hasClass(window.app, "#info-line [info-field=articulations]", "unavailable"));
}

TEST_CASE("a floating info line opens its Articulations menu, which it makes in its own window", "[ui]")
{
	// #3381, p. 1290: the info line makes the Articulations field's pop-up menu in the document it is in, as the key
	// editor does, and takes it away with it: the window of a floating info line (#1322) has no menu of its own.
	Window window;
	window.app.setDpRatio(0.8F); // the info line's last fields fit CI's 1024 pixels
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t part = window.addPart(midi, 0, 4 * g_quarter, "Keys");
	const Json map = window
						 .call("articulationMap.add",
							 {{"name", "Strings"}, {"groups", {"Length"}},
								 {"articulations",
									 {{{"name", "Legato"}, {"type", "attribute"}, {"group", 0}},
										 {{"name", "Spiccato"}, {"type", "attribute"}, {"group", 0}}}}})
						 .at("map")
						 .at("id");
	window.call("track.set", {{"track", midi}, {"articulationMap", map}});
	const uint64_t note =
		window
			.call("note.add",
				{{"part", part},
					{"notes", {{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}}}}})
			.at("notes")
			.at(0)
			.at("id")
			.get<uint64_t>();
	const auto attributesOf = [&]
	{
		const Json shown = window.part(part); // the temporary must outlive the loop over its notes
		for (const Json& each : shown.at("notes"))
			if (each.at("id") == note)
				return each.value("articulations", Json::array());
		return Json::array();
	};
	const std::string editor = "inPlace:" + std::to_string(midi);
	const auto select = [&]
	{
		window.call("editor.set", {{"editor", editor}, {"selection", Json::array({{{"part", part}, {"note", note}}})}});
	};
	window.call("editor.inPlace", {{"tracks", {midi}}, {"open", true}});
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("editor.get", {{"editor", editor}}).value("open", false) == true; }));
	select();
	REQUIRE(window.shows("#info-line textdisplay[field=articulations]", ""));

	// Floated into a window of its own, whose document has no menu: the info line makes one there.
	ui::Docking& docking = window.app.appUi().docking();
	docking.setStripPlace("project", "infoLine", "floating");
	REQUIRE(window.app.waitUntil([&docking] { return docking.stripWindow("infoLine") != nullptr; }));
	const ui::WindowId floating = docking.stripWindow("infoLine")->id();
	// A window of the strip's own, wide enough for its last field and the button beside it.
	window.app.shell().setBounds(floating, {0, 0, 1000, 120});
	window.app.shell().step(std::chrono::milliseconds(0));
	const auto stripElements = [&](const std::string& selector)
	{ return window.app.ui().dom(floating, selector, 0).at("elements"); };
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json found = stripElements("#strip button.articulation-menu");
			return !found.empty() && found.at(0).at("visible") == true;
		}));
	select(); // a selection again, which the floating info line follows
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json shown = stripElements("#strip textdisplay[field=pitch]");
			return !shown.empty() && shown.at(0).at("attributes").value("value", std::string()) == "C3";
		}));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json shown = stripElements("#strip [info-field=articulations]");
			if (shown.empty())
				return false;
			const Json classes = shown.at(0).value("classes", Json::array());
			return std::find(classes.begin(), classes.end(), "unavailable") == classes.end();
		}));
	const std::string spiccato = "#info-line-articulations-menu menuitem[articulation=Spiccato]";
	window.app.ui().click(floating, {"#strip button.articulation-menu", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json found = stripElements(spiccato);
			return !found.empty() && found.at(0).at("visible") == true;
		}));
	window.app.ui().click(floating, {spiccato, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(window.app.waitUntil([&] { return attributesOf() == Json{"Spiccato"}; }));

	// Docked again, the info line's window takes its menu away, and the docked one has a menu of its own.
	docking.setStripPlace("project", "infoLine", "top");
	REQUIRE(window.app.waitUntil([&docking] { return docking.stripWindow("infoLine") == nullptr; }));
	REQUIRE(
		window.app.waitUntil([&] { return window.shows("#info-line textdisplay[field=articulations]", "Spiccato"); }));
	window.click("#info-line button.articulation-menu");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const std::string legato = "#info-line-articulations-menu menuitem[articulation=Legato]";
			const Json found = elements(window.app, legato);
			return !found.empty() && found.at(0).at("visible") == true;
		}));
}

TEST_CASE("Ctrl+Enter in the info line takes the first part's own value for all, and only that take", "[ui]")
{
	Window window;
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t first = window.addPart(midi, 4 * g_quarter, 4 * g_quarter, "Intro");
	const uint64_t second = window.addPart(midi, 12 * g_quarter, 8 * g_quarter, "Verse");
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 2; }));
	window.display.select({second, first});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#info-line", "multiple"); }));
	REQUIRE(window.shows("#info-line textdisplay[field=length]", "0001.00.00.000"));

	// The first part's length, untouched, with Ctrl+Enter: the 2-bar part becomes 1 bar long too.
	window.click("#info-line textdisplay[field=length]", ui::MouseButton::Left, 2);
	window.app.ui().key(std::nullopt, "Ctrl+Enter");
	REQUIRE(window.app.waitUntil([&] { return window.part(second).at("length") == 4 * g_quarter; }));
	CHECK(window.part(first).at("length") == 4 * g_quarter);

	// The next edit, taken by leaving the field, is relative again: both move by as much.
	window.click("#info-line textdisplay[field=start]", ui::MouseButton::Left, 2);
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().text(std::nullopt, "3.1.1.0");
	window.click("#info-line [info-field=name] .info-label");
	REQUIRE(window.app.waitUntil([&] { return window.part(first).at("position") == 8 * g_quarter; }));
	CHECK(window.part(second).at("position") == 16 * g_quarter);
}

TEST_CASE("the info line edits an audio event's name and volume", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"timeBase", "linear"}});
	const Json media =
		window.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = window.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const uint64_t event =
		window
			.call("audioEvent.add", {{"track", audio}, {"clip", clip.at("id")}, {"position", 96000}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("audioEvents").size() == 1; }));
	window.display.select({event});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "take"));
	// The name is the event's own (#1313), its clip's while it has none.
	window.type("#info-line textdisplay[field=name]", "Lead");
	REQUIRE(window.app.waitUntil([&] { return window.find("audioEvents", event).at("name") == "Lead"; }));
	CHECK(window.shows("#info-line textdisplay[field=name]", "Lead"));
	CHECK_FALSE(hasClass(window.app, "#info-line [info-field=volume]", "unavailable"));
	window.type("#info-line valuefield[field=volume]", "-6");
	REQUIRE(window.app.waitUntil([&] { return window.find("audioEvents", event).at("volume") == -6.0; }));
	window.call("history.undo");
	CHECK(window.app.waitUntil([&] { return window.find("audioEvents", event).at("volume") == 0.0; }));
}

TEST_CASE("an untouched Ctrl+Enter on the volume gives every selected audio event the first one's volume", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"timeBase", "linear"}});
	const Json media =
		window.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = window.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const auto add = [&](int64_t position, double volume)
	{
		return window
			.call("audioEvent.add",
				{{"track", audio}, {"clip", clip.at("id")}, {"position", position}, {"length", 24000},
					{"volume", volume}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t first = add(96000, -4.5);
	const uint64_t second = add(192000, 0.0);
	const uint64_t third = add(288000, -12.0);
	const auto volume = [&window](uint64_t id) { return window.find("audioEvents", id).at("volume").get<double>(); };
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("audioEvents").size() == 3; }));
	// The first one is the one that starts first, whatever the order selected in.
	window.display.select({third, second, first});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#info-line", "multiple"); }));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const std::string shown = attribute(window.app, "#info-line valuefield[field=volume]", "value");
			return !shown.empty() && std::stod(shown) == -4.5;
		}));
	const int64_t position = window.historyPosition();

	// Double-clicked, nothing typed, Ctrl+Enter: the field sends no change, and the first one's volume goes to all.
	window.click("#info-line valuefield[field=volume]", ui::MouseButton::Left, 2);
	window.app.ui().key(std::nullopt, "Ctrl+Enter");
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(window.app.waitUntil([&] { return volume(second) == -4.5 && volume(third) == -4.5; }));
	CHECK(volume(first) == -4.5);
	// As one undo step.
	CHECK(window.historyPosition() == position + 1);
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return volume(third) == -12.0; }));
	CHECK(volume(second) == 0.0);
	CHECK(volume(first) == -4.5);
}

TEST_CASE(
	"the info line shows the marker selected on the marker track, and its edits change every selected one", "[ui]")
{
	Window window;
	window.addTrack({{"type", "marker"}});
	const auto add = [&window](const Json& parameters)
	{ return window.call("marker.add", parameters).at("marker").at("id").get<uint64_t>(); };
	const uint64_t intro = add({{"position", g_quarter}, {"name", "Intro"}});
	const uint64_t verse =
		add({{"type", "cycle"}, {"position", 4 * g_quarter}, {"end", 8 * g_quarter}, {"name", "Verse"}});
	const auto marker = [&window](uint64_t id) { return window.find("markers", id); };
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, ".marker-label").size() == 2; }));
	const size_t steps = window.call("history.get").at("steps").size();

	// A click on a marker on the marker track shows it: its description, position, end and length.
	window.app.ui().click(std::nullopt, {".marker-label", 1, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Verse"));
	CHECK(hasClass(window.app, "#info-line", "markers"));
	CHECK_FALSE(hasClass(window.app, "#info-line", "empty"));
	CHECK(attribute(window.app, "#info-line textdisplay[field=start]", "value") == "0002.01.01.000");
	CHECK(attribute(window.app, "#info-line textdisplay[field=end]", "value") == "0003.01.01.000");
	CHECK(attribute(window.app, "#info-line textdisplay[field=length]", "value") == "0001.00.00.000");
	for (const char* field : {"volume", "mute", "lock"})
		CHECK(hasClass(window.app, std::string("#info-line [info-field=") + field + "]", "unavailable"));

	// Each field edits it with marker.set; a new position keeps a cycle marker's length.
	window.type("#info-line textdisplay[field=name]", "Chorus");
	REQUIRE(window.app.waitUntil([&] { return marker(verse).at("name") == "Chorus"; }));
	window.type("#info-line textdisplay[field=start]", "3.1.1.0");
	REQUIRE(window.app.waitUntil([&] { return marker(verse).at("position") == 8 * g_quarter; }));
	CHECK(marker(verse).at("end") == 12 * g_quarter);
	REQUIRE(window.shows("#info-line textdisplay[field=end]", "0004.01.01.000"));
	window.type("#info-line textdisplay[field=end]", "5.1.1.0");
	REQUIRE(window.app.waitUntil([&] { return marker(verse).at("end") == 16 * g_quarter; }));
	REQUIRE(window.shows("#info-line textdisplay[field=length]", "0002.00.00.000"));
	window.type("#info-line textdisplay[field=length]", "1.0.0.0");
	REQUIRE(window.app.waitUntil([&] { return marker(verse).at("end") == 12 * g_quarter; }));
	CHECK(window.call("history.get").at("steps").size() == steps + 4);
	// The info line edits from the markers it shows, which follow the engine's a step or more later: the next edit
	// must start from this end (#929).
	REQUIRE(window.shows("#info-line textdisplay[field=end]", "0004.01.01.000"));

	// With several selected the first one shows, a position marker without end and length, and an edit changes all
	// of them, relative to the first one's value, in one undo step.
	window.app.ui().click(std::nullopt, {".marker-label", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Intro"));
	CHECK(hasClass(window.app, "#info-line", "multiple"));
	CHECK(hasClass(window.app, "#info-line [info-field=end]", "unavailable"));
	CHECK(hasClass(window.app, "#info-line [info-field=length]", "unavailable"));
	window.type("#info-line textdisplay[field=start]", "1.3.1.0");
	REQUIRE(window.app.waitUntil([&] { return marker(intro).at("position") == 2 * g_quarter; }));
	CHECK(marker(verse).at("position") == 9 * g_quarter);
	CHECK(marker(verse).at("end") == 13 * g_quarter);
	REQUIRE(window.shows("#info-line textdisplay[field=start]", "0001.03.01.000"));
	window.type("#info-line textdisplay[field=name]", "Song");
	REQUIRE(window.app.waitUntil([&] { return marker(intro).at("name") == "Song"; }));
	CHECK(marker(verse).at("name") == "Song");
	CHECK(window.call("history.get").at("steps").size() == steps + 6);
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return marker(intro).at("name") == "Intro"; }));
	CHECK(marker(verse).at("name") == "Chorus");
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Intro"));

	// With Ctrl+Enter every one gets the value typed.
	window.type("#info-line textdisplay[field=start]", "4.1.1.0", "Ctrl+Enter");
	REQUIRE(window.app.waitUntil([&] { return marker(intro).at("position") == 12 * g_quarter; }));
	CHECK(marker(verse).at("position") == 12 * g_quarter);

	// Selecting an event shows the event again.
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t part = window.addPart(midi, 0, 4 * g_quarter, "Part");
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 1; }));
	window.display.select({part});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Part"));
	CHECK_FALSE(hasClass(window.app, "#info-line", "markers"));
	CHECK_FALSE(hasClass(window.app, "#info-line [info-field=mute]", "unavailable"));
}

TEST_CASE("the project window selects events or markers, and the info line shows the ones selected", "[ui]")
{
	Window window;
	window.addTrack({{"type", "marker"}});
	const auto add = [&window](const Json& parameters)
	{ return window.call("marker.add", parameters).at("marker").at("id").get<uint64_t>(); };
	const uint64_t intro = add({{"position", g_quarter}, {"name", "Intro"}});
	const uint64_t verse =
		add({{"type", "cycle"}, {"position", 4 * g_quarter}, {"end", 8 * g_quarter}, {"name", "Verse"}});
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t part = window.addPart(midi, 0, 4 * g_quarter, "Part");
	const auto marker = [&window](uint64_t id) { return window.find("markers", id); };
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, ".marker-label").size() == 2; }));
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 1; }));
	const ui::MarkerLines& lines = *window.app.appUi().markerLines();
	const auto clickMarker = [&window](int index, const std::vector<std::string>& modifiers = {})
	{
		window.app.ui().click(
			std::nullopt, {".marker-label", index, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
		window.app.shell().step(std::chrono::milliseconds(0));
	};

	// A marker clicked again after an event was selected shows again: selecting an event deselects the markers.
	clickMarker(1);
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Verse"));
	// The info line's setup pane names the fields as the info line does (p. 430).
	const auto paneLabels = [&window]
	{
		return element(window.app, "#info-line-setup [setup-section=name]").at("text").get<std::string>() + "/" +
			element(window.app, "#info-line-setup [setup-section=start]").at("text").get<std::string>();
	};
	REQUIRE(window.app.waitUntil([&] { return paneLabels() == "Description/Position"; }));
	window.display.select({part});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Part"));
	REQUIRE(window.app.waitUntil([&] { return paneLabels() == "Name/Start"; }));
	REQUIRE(window.app.waitUntil([&] { return lines.selection().empty(); }));
	CHECK(!hasClass(window.app, ".marker-label[marker=" + std::to_string(verse) + "]", "selected"));
	// On the cycle marker beside its label: a click in the same place this soon would be a double click.
	Rml::ElementList labels;
	Rml::Context& context = window.app.main().context();
	for (int i = 0; i < context.GetNumDocuments() && labels.empty(); ++i)
		context.GetDocument(i)->QuerySelectorAll(labels, ".marker-label");
	REQUIRE(labels.size() == 2);
	Rml::Element& label = *labels[1];
	window.app.ui().click(std::nullopt,
		{"", 0,
			ui::Point{static_cast<int>(label.GetAbsoluteLeft() + label.GetOffsetWidth() + 20.0F),
				static_cast<int>(label.GetAbsoluteTop() + (label.GetOffsetHeight() / 2.0F))}},
		ui::MouseButton::Left, 1, {});
	REQUIRE(window.app.waitUntil([&] { return lines.selection() == std::vector<uint64_t>{verse}; }));
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Verse"));
	CHECK(hasClass(window.app, "#info-line", "markers"));
	CHECK(window.display.selection().empty());

	// Ctrl+Enter on the first marker's own value, typed again, gives every selected marker that value, and leaves the
	// part.
	window.display.select({part});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Part"));
	clickMarker(1);
	clickMarker(0, {"ctrl"});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Intro"));
	REQUIRE(hasClass(window.app, "#info-line", "multiple"));
	const size_t steps = window.call("history.get").at("steps").size();
	window.type("#info-line textdisplay[field=start]", "1.2.1.0", "Ctrl+Enter");
	REQUIRE(window.app.waitUntil([&] { return marker(verse).at("position") == g_quarter; }));
	CHECK(marker(verse).at("end") == 5 * g_quarter);
	CHECK(marker(intro).at("position") == g_quarter);
	CHECK(window.part(part).at("position") == 0);
	CHECK(window.part(part).at("name") == "Part");
	CHECK(window.call("history.get").at("steps").size() == steps + 1);

	// A selection naming a marker the project no longer has shows nothing.
	window.call("marker.remove", {{"markers", {verse, intro}}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("markers").empty(); }));
	// No reload left that would drop the next selection before the info line sees it.
	REQUIRE(window.app.waitUntil([&] { return !lines.loading() && lines.selection().empty(); }));
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, "#info-line", "markers"); }));
	window.app.appUi().markerLines()->setSelection({verse});
	// Only showMarkers' branch for markers the project doesn't have sets both.
	CHECK(window.app.waitUntil(
		[&] { return hasClass(window.app, "#info-line", "markers") && hasClass(window.app, "#info-line", "empty"); }));
}

TEST_CASE(
	"the info line moves cycle markers by position alone, and parses a typed length at each marker (#599)", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack({{"type", "marker"}, {"timeBase", "musical"}});
	// 120 BPM for two bars, 60 BPM after, so that a time in seconds isn't the same stretch in beats everywhere.
	window.call("tempo.add", {{"position", 8 * g_quarter}, {"bpm", 60.0}, {"ramp", false}});
	const auto add = [&window, track](int64_t position, int64_t end, const char* name)
	{
		return window
			.call("marker.add",
				{{"track", track}, {"type", "cycle"}, {"position", position}, {"end", end}, {"name", name}})
			.at("marker")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t early = add(0, 4 * g_quarter, "Early");
	const uint64_t late = add(12 * g_quarter, 16 * g_quarter, "Late");
	const auto marker = [&window](uint64_t id) { return window.find("markers", id); };
	const ui::MarkerLines& lines = *window.app.appUi().markerLines();
	const auto select = [&window, &lines](const std::vector<uint64_t>& ids, const char* first)
	{
		// The marker lines have the markers and no read is out: an answer read before marker.add drops a selection
		// of markers it doesn't have, which an asan run once did.
		REQUIRE(window.app.waitUntil(
			[&]
			{
				const std::vector<ui::MarkerItem>& known = lines.markers().markers;
				return !lines.loading() &&
					std::all_of(ids.begin(), ids.end(),
						[&](uint64_t id)
						{
							return std::any_of(
								known.begin(), known.end(), [id](const ui::MarkerItem& item) { return item.id == id; });
						});
			}));
		window.app.appUi().markerLines()->setSelection(ids);
		window.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(window.shows("#info-line textdisplay[field=name]", first));
		REQUIRE(lines.selection() == ids);
	};

	// A new position alone: the marker keeps its length in beats, though 4 beats across the tempo change are not as
	// many seconds as before.
	select({early}, "Early");
	window.type("#info-line textdisplay[field=start]", "2.3.1.0");
	REQUIRE(window.app.waitUntil([&] { return marker(early).at("position") == 6 * g_quarter; }));
	CHECK(marker(early).at("end") == 10 * g_quarter);

	// Ctrl+Enter on the length gives every selected cycle marker the length typed, counted from its own start.
	select({early, late}, "Early");
	window.type("#info-line textdisplay[field=length]", "0.2.0.0", "Ctrl+Enter");
	REQUIRE(window.app.waitUntil([&] { return marker(late).at("end") == 14 * g_quarter; }));
	CHECK(marker(early).at("end") == 8 * g_quarter);
}

TEST_CASE("an untouched Ctrl+Enter on a marker's start gives every selected marker the first one's position", "[ui]")
{
	Window window;
	window.addTrack({{"type", "marker"}});
	const auto add = [&window](const Json& parameters)
	{ return window.call("marker.add", parameters).at("marker").at("id").get<uint64_t>(); };
	const uint64_t verse =
		add({{"type", "cycle"}, {"position", 4 * g_quarter}, {"end", 8 * g_quarter}, {"name", "Verse"}});
	// Every label in view: CI's screens make the window 1024 pixels wide, where the timeline beside the inspector shows
	// less than 10 quarters.
	const uint64_t outro = add({{"position", 6 * g_quarter}, {"name", "Outro"}});
	// The first marker in time added last: the info line shows the first one in timeline order, not by id (#684).
	const uint64_t intro = add({{"position", 2 * g_quarter}, {"name", "Intro"}});
	const auto marker = [&window](uint64_t id) { return window.find("markers", id); };
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, ".marker-label").size() == 3; }));
	const auto clickMarker = [&window](int index, const std::vector<std::string>& modifiers = {})
	{
		window.app.ui().click(
			std::nullopt, {".marker-label", index, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
		window.app.shell().step(std::chrono::milliseconds(0));
	};

	// All three selected, the last one first: the one that starts first shows.
	clickMarker(2);
	clickMarker(1, {"ctrl"});
	clickMarker(0, {"ctrl"});
	const ui::MarkerLines& lines = *window.app.appUi().markerLines();
	REQUIRE(window.app.waitUntil([&] { return lines.selection().size() == 3; }));
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Intro"));
	REQUIRE(hasClass(window.app, "#info-line", "multiple"));
	REQUIRE(window.shows("#info-line textdisplay[field=start]", "0001.03.01.000"));
	const int64_t position = window.historyPosition();

	// Double-clicked, nothing typed, Ctrl+Enter: the display sends no change, and the first one's position goes to
	// all, a cycle marker keeping its length.
	window.click("#info-line textdisplay[field=start]", ui::MouseButton::Left, 2);
	window.app.ui().key(std::nullopt, "Ctrl+Enter");
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(window.app.waitUntil([&] { return marker(outro).at("position") == 2 * g_quarter; }));
	CHECK(marker(verse).at("position") == 2 * g_quarter);
	CHECK(marker(verse).at("end") == 6 * g_quarter);
	CHECK(marker(intro).at("position") == 2 * g_quarter);
	// As one undo step.
	CHECK(window.historyPosition() == position + 1);
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return marker(outro).at("position") == 6 * g_quarter; }));
	CHECK(marker(verse).at("position") == 4 * g_quarter);
	CHECK(marker(verse).at("end") == 8 * g_quarter);
	CHECK(marker(intro).at("position") == 2 * g_quarter);
}

TEST_CASE("the info line shows the selected automation points, and its Terminator field makes a gap", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack({{"type", "audio"}});
	window.call("track.set", {{"track", track}, {"timeBase", "musical"}});
	const auto lane = window.call("automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}})
						  .at("lane")
						  .at("id")
						  .get<uint64_t>();
	// The first point in time added last: the one that starts first shows.
	window.call("automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 2 * g_quarter}, {"value", -6.0}}, {{"position", 4 * g_quarter}, {"value", 0.0}},
					{{"position", g_quarter}, {"value", -12.0}}}}});
	const auto points = [&window, track]
	{
		const Json all = window.call("automationLane.list", {{"track", track}}).at("lanes").at(0).at("points");
		return std::vector<Json>(all.begin(), all.end()); // by position
	};
	const uint64_t first = points().at(0).at("id").get<uint64_t>();
	const uint64_t second = points().at(1).at("id").get<uint64_t>();
	// Its automation track shows once the display knows the lane, and only points that show stay selected.
	REQUIRE(window.app.waitUntil([&] { return !window.display.project().at("automation").empty(); }));
	window.display.showAutomation(track, true);
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const std::vector<uint64_t>& shown = window.display.laneAutomation();
			return window.display.automationTargets(track) != nullptr &&
				std::find(shown.begin(), shown.end(), lane) != shown.end();
		}));

	// Two selected: the first one's position and value, the other fields unavailable.
	window.display.selectPoints({{lane, {second, first}}});
	REQUIRE(window.shows("#info-line textdisplay[field=start]", "0001.02.01.000"));
	CHECK(hasClass(window.app, "#info-line", "points"));
	CHECK(hasClass(window.app, "#info-line", "multiple"));
	CHECK(attribute(window.app, "#info-line textdisplay[field=value]", "value") == "-12");
	CHECK(element(window.app, "#info-line [info-field=start] .info-label").at("text") == "Position");
	CHECK(hasClass(window.app, "#info-line [info-field=name]", "unavailable"));
	CHECK(hasClass(window.app, "#info-line [info-field=volume]", "unavailable"));
	CHECK_FALSE(hasClass(window.app, "#info-line [info-field=terminator]", "unavailable"));
	CHECK(element(window.app, "#info-line button[field=terminator]").at("text") == "No");

	// Relative to the first one's position and value, each one an undo step.
	const int64_t position = window.historyPosition();
	window.type("#info-line textdisplay[field=start]", "1.3.1.0");
	REQUIRE(window.app.waitUntil([&] { return points().at(0).at("position") == 2 * g_quarter; }));
	CHECK(points().at(1).at("position") == 3 * g_quarter);
	window.type("#info-line textdisplay[field=value]", "-9");
	REQUIRE(window.app.waitUntil([&] { return points().at(0).at("value") == Catch::Approx(-9.0); }));
	CHECK(points().at(1).at("value") == Catch::Approx(-3.0));
	CHECK(window.historyPosition() == position + 2);
	// With Ctrl+Enter the value typed for all, kept in the parameter's range.
	window.type("#info-line textdisplay[field=value]", "100", "Ctrl+Enter");
	REQUIRE(window.app.waitUntil([&] { return points().at(0).at("value") == Catch::Approx(6.0); }));
	CHECK(points().at(1).at("value") == Catch::Approx(6.0));
	CHECK(points().at(2).at("value") == Catch::Approx(0.0));

	// One point selected, Terminator set to Yes: the gap up to the next point (p. 881), one undo step.
	window.display.selectPoints({{lane, {second}}});
	REQUIRE(window.shows("#info-line textdisplay[field=start]", "0001.04.01.000"));
	CHECK_FALSE(hasClass(window.app, "#info-line", "multiple"));
	const int64_t before = window.historyPosition();
	window.click("#info-line button[field=terminator]");
	REQUIRE(window.app.waitUntil([&] { return points().at(1).value("terminator", false); }));
	CHECK_FALSE(points().at(0).value("terminator", false));
	CHECK(window.historyPosition() == before + 1);
	REQUIRE(window.app.waitUntil(
		[&] { return element(window.app, "#info-line button[field=terminator]").at("text") == "Yes"; }));
	// Clicked again, it clears Terminator.
	window.click("#info-line button[field=terminator]");
	REQUIRE(window.app.waitUntil([&] { return !points().at(1).value("terminator", false); }));
	REQUIRE(window.app.waitUntil(
		[&] { return element(window.app, "#info-line button[field=terminator]").at("text") == "No"; }));
	CHECK(window.historyPosition() == before + 2);
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return points().at(1).value("terminator", false); }));
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return !points().at(1).value("terminator", false); }));

	// With Trim on, the trim curve's points are the ones selected: changes in dB, without a Terminator (p. 888).
	const std::vector<Json> own = points();
	window.call("automation.set", {{"trim", true}});
	window.call("automationPoint.add", {{"lane", lane}, {"points", {{{"position", g_quarter}, {"value", 3.0}}}}});
	const auto trim = [&window, track]
	{ return window.call("automationLane.list", {{"track", track}}).at("lanes").at(0).at("trim").at(0); };
	REQUIRE(window.app.waitUntil(
		[&] { return window.display.project().at("automation").at(0).at("trim") == Json::array({trim()}); }));
	window.display.selectPoints({{lane, {trim().at("id").get<uint64_t>()}}});
	REQUIRE(window.app.waitUntil(
		[&] { return attribute(window.app, "#info-line textdisplay[field=value]", "value") == "3"; }));
	CHECK(hasClass(window.app, "#info-line [info-field=terminator]", "unavailable"));
	window.type("#info-line textdisplay[field=value]", "-20");
	REQUIRE(window.app.waitUntil([&] { return trim().at("value") == Catch::Approx(-20.0); }));
	CHECK(points() == own);
	window.call("automation.set", {{"trim", false}});
	REQUIRE(window.app.waitUntil([&] { return window.display.selectedPoints().empty(); }));

	// An event selected gives the info line back to the events.
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t part = window.addPart(midi, 0, 4 * g_quarter, "Part");
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 1; }));
	window.display.select({part});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Part"));
	CHECK_FALSE(hasClass(window.app, "#info-line", "points"));
	CHECK(window.display.selectedPoints().empty());
	CHECK(hasClass(window.app, "#info-line [info-field=terminator]", "unavailable"));
	CHECK_FALSE(hasClass(window.app, "#info-line [info-field=name]", "unavailable"));

	// A marker selected after the points shows its description.
	window.addTrack({{"type", "marker"}});
	const uint64_t marker = window.call("marker.add", {{"position", 2 * g_quarter}, {"name", "Intro"}})
								.at("marker")
								.at("id")
								.get<uint64_t>();
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("markers").size() == 1; }));
	window.display.selectPoints({{lane, {first}}});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#info-line", "points"); }));
	window.app.appUi().markerLines()->pick({marker}); // as a click does, which deselects the points (#2011)
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Intro"));
	CHECK(hasClass(window.app, "#info-line", "markers"));
	CHECK_FALSE(hasClass(window.app, "#info-line [info-field=name]", "unavailable"));
	CHECK(element(window.app, "#info-line [info-field=name] .info-label").at("text") == "Description");
}

TEST_CASE("the default theme's inspector, info line and status line look as the mockup shows them", "[ui]")
{
	// #1316: the track's name in the titles' font over section headers without bars, the info line's values plain after
	// their muted labels, and thin lines between the info line's and the status line's fields. CI's screens are 1024
	// pixels wide.
	Window window(1000);
	window.app.appUi().docking().setVisible("project", "statusLine", true);
	// The image has Record Enable off.
	window.call("settings.set", {{"key", "editing.recordSelectedMidi"}, {"value", false}});
	const uint64_t keys = window.addTrack({{"type", "midi"}, {"name", "Keys"}, {"color", "#e12ad8"}});
	const uint64_t verse = window.addPart(keys, 4 * g_quarter, 8 * g_quarter, "Verse");
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 1; }));
	window.list.select({keys});
	window.display.select({verse});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Verse"));
	REQUIRE(window.app.waitUntil([&] { return !element(window.app, "#record-time").value("text", "").empty(); }));
	window.app.shell().step(std::chrono::milliseconds(0));

	// Each of them cut from the window, the inspector's top only, so that its later sections don't touch the image.
	const ui::Image shot = window.app.screenshot("inspector-info-status-window", {1000, 600});
	const auto cut = [&](const std::string& selector, int most)
	{
		const Json box = element(window.app, selector).at("box");
		const int x = box.at("x").get<int>();
		const int y = box.at("y").get<int>();
		const int width = box.at("width").get<int>();
		const int height = std::min(box.at("height").get<int>(), most);
		REQUIRE(x >= 0);
		REQUIRE(y >= 0);
		REQUIRE(x + width <= shot.width);
		REQUIRE(y + height <= shot.height);
		ui::Image part{width, height, {}};
		for (int row = y; row < y + height; ++row)
		{
			const auto begin = shot.pixels.begin() + (((static_cast<std::ptrdiff_t>(row) * shot.width) + x) * 4);
			part.pixels.insert(part.pixels.end(), begin, begin + (static_cast<std::ptrdiff_t>(width) * 4));
		}
		return part;
	};
	test::UiApp::checkGolden("default-theme-inspector", cut(".inspector", 240));
	test::UiApp::checkGolden("default-theme-info-line", cut("#info-line", 40));
	test::UiApp::checkGolden("default-theme-status-line", cut("#status-line", 40));

	// A line only before the fields after a shown one: with a selection range, which has no Name, Range Start is the
	// first shown field and has none.
	const auto line = [&window](const std::string& field)
	{
		window.app.shell().step(std::chrono::milliseconds(0));
		Rml::Context& context = window.app.main().context();
		Rml::Element* found = nullptr;
		for (int i = 0; i < context.GetNumDocuments() && found == nullptr; ++i)
			found = context.GetDocument(i)->QuerySelector("#info-line [info-field=" + field + "]");
		REQUIRE(found != nullptr);
		return found->GetBox().GetEdge(Rml::BoxArea::Border, Rml::BoxEdge::Left);
	};
	CHECK(line("start") > 0.0F);
	window.display.setTool(ui::Tool::RangeSelection);
	window.display.setRange(ui::RangeSelection{48000, 96000, {keys}});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#info-line [info-field=name]", "unavailable"); }));
	CHECK(line("start") == 0.0F);
	CHECK(line("end") > 0.0F);
}

TEST_CASE("the inspector's word-labeled toggle buttons hold their labels", "[ui]")
{
	// The shared 20 dp toggle has room for a letter or an icon. A word label takes a text toggle's width plus side
	// padding, so the label stays inside the button (#2492).
	Window window;
	const uint64_t notes = window.addTrack({{"type", "midi"}, {"name", "Notes"}});
	window.list.select({notes});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Notes"));
	const auto check = [&window](const std::string& selector, const std::string& label)
	{
		REQUIRE(window.app.waitUntil(
			[&]
			{
				Rml::Element* button = findElement(window.app, selector);
				return button != nullptr && button->GetBox().GetSize().x > 0.0F;
			}));
		checkLabelFits(window.app, selector, label);
	};
	check(".inspector [section=quickControls] button[control=quickControls-learn]", "Learn");
	check(".inspector [section=noteExpression] button[control=noteExpression-learn]", "Learn");
	check(".inspector [section=noteExpression] button[control=noteExpression-bypass]", "Bypass");
	check(".inspector [section=modifiers] button[control=modifiers-bypass]", "Bypass");
	check(".inspector [section=midiSends] button[control=midiSends-pre]", "Pre");

	// The chord track's Custom Voicing options are shown for the piano library.
	const uint64_t chords = window.addTrack({{"type", "chord"}, {"name", "Chords"}});
	window.call("chord.setTrack", {{"voicing", {{"library", "piano"}}}});
	window.list.select({chords});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Chords"));
	check(".inspector [section=chordTrack] button[control=chordAddRoot]", "Root");
	check(".inspector [section=chordTrack] button[control=chordFattenUp]", "Fat");
}

TEST_CASE("the default theme's inspector shows the selected track's color before its name", "[ui]")
{
	// #1316: a swatch in the track's color, which is user data, following a change of it; a track without a color has
	// none.
	Window window;
	const uint64_t keys = window.addTrack({{"type", "midi"}, {"name", "Keys"}, {"color", "#e12ad8"}});
	const uint64_t plain = window.addTrack({{"type", "midi"}, {"name", "Plain"}});
	const std::string selector = ".inspector .inspector-color";
	const auto swatch = [&window, &selector]
	{
		window.app.shell().step(std::chrono::milliseconds(0));
		Rml::Context& context = window.app.main().context();
		Rml::Element* found = nullptr;
		for (int i = 0; i < context.GetNumDocuments() && found == nullptr; ++i)
			found = context.GetDocument(i)->QuerySelector(selector);
		REQUIRE(found != nullptr);
		return found;
	};
	const auto shows = [&](const std::string& color)
	{ return window.app.waitUntil([&] { return attribute(window.app, selector, "color") == color; }); };

	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	REQUIRE(shows("#e12ad8"));
	CHECK(swatch()->GetComputedValues().background_color() == Rml::Colourb(0xe1, 0x2a, 0xd8, 255));
	CHECK(swatch()->GetComputedValues().display() != Rml::Style::Display::None);
	CHECK(swatch()->GetBox().GetSize().x > 0.0F);

	window.call("track.set", {{"track", keys}, {"color", "#20c040"}});
	REQUIRE(shows("#20c040"));
	CHECK(swatch()->GetComputedValues().background_color() == Rml::Colourb(0x20, 0xc0, 0x40, 255));

	window.list.select({plain});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Plain"));
	REQUIRE(shows(""));
	CHECK(swatch()->GetComputedValues().display() == Rml::Style::Display::None);
}

TEST_CASE("the default theme's info line shows the selected event's color before its name", "[ui]")
{
	// #1316: a swatch in the event's own color, or else its track's, which are user data; an event on a track without a
	// color and without one of its own has none, and neither has a marker.
	Window window;
	const uint64_t keys = window.addTrack({{"type", "midi"}, {"name", "Keys"}, {"color", "#e12ad8"}});
	const uint64_t plain = window.addTrack({{"type", "midi"}, {"name", "Plain"}});
	const uint64_t verse = window.addPart(keys, 0, 4 * g_quarter, "Verse");
	const uint64_t bridge = window.addPart(plain, 0, 4 * g_quarter, "Bridge");
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 2; }));
	const std::string selector = "#info-line .info-color";
	const auto swatch = [&window, &selector]
	{
		window.app.shell().step(std::chrono::milliseconds(0));
		Rml::Context& context = window.app.main().context();
		Rml::Element* found = nullptr;
		for (int i = 0; i < context.GetNumDocuments() && found == nullptr; ++i)
			found = context.GetDocument(i)->QuerySelector(selector);
		REQUIRE(found != nullptr);
		return found;
	};
	const auto shows = [&](const std::string& color)
	{ return window.app.waitUntil([&] { return attribute(window.app, selector, "color") == color; }); };

	window.display.select({verse});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Verse"));
	REQUIRE(shows("#e12ad8"));
	CHECK(swatch()->GetComputedValues().background_color() == Rml::Colourb(0xe1, 0x2a, 0xd8, 255));
	CHECK(swatch()->GetComputedValues().display() != Rml::Style::Display::None);
	CHECK(swatch()->GetBox().GetSize().x > 0.0F);

	// Its own color wins over its track's.
	window.call("event.set", {{"events", {verse}}, {"color", "#20c040"}});
	REQUIRE(shows("#20c040"));
	CHECK(swatch()->GetComputedValues().background_color() == Rml::Colourb(0x20, 0xc0, 0x40, 255));

	window.display.select({bridge});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Bridge"));
	REQUIRE(shows(""));
	CHECK(swatch()->GetComputedValues().display() == Rml::Style::Display::None);
	window.call("event.set", {{"events", {bridge}}, {"color", "#2040c0"}});
	REQUIRE(shows("#2040c0"));

	// A marker has none.
	window.addTrack({{"type", "marker"}});
	const uint64_t marker =
		window.call("marker.add", {{"position", 0}, {"name", "Intro"}}).at("marker").at("id").get<uint64_t>();
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("markers").size() == 1; }));
	window.app.appUi().markerLines()->pick({marker});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Intro"));
	REQUIRE(shows(""));
}

TEST_CASE("the inspector's Delay field changes the delay of audio, MIDI and instrument tracks", "[ui]")
{
	Window window(1024);
	const std::string field = ".inspector valuefield[control=delay]";
	const std::string row = ".inspector [row=delay]";
	const uint64_t group = window.addTrack({{"type", "group"}, {"name", "Group"}});
	for (const std::string type : {"audio", "midi", "instrument"})
	{
		INFO(type);
		const uint64_t track = window.addTrack({{"type", type}, {"name", type}});
		REQUIRE(window.app.waitUntil(
			[&]
			{
				return !window.display.project().at("tracks").empty() &&
					window.display.project().at("tracks").back().at("id") == track;
			}));
		window.list.select({track});
		REQUIRE(window.shows(".inspector textdisplay.inspector-name", type));
		CHECK(!hasClass(window.app, row, "unavailable"));
		REQUIRE(window.shows(field, "0"));
		const int64_t before = window.historyPosition();
		window.type(field, "-12.5");
		REQUIRE(window.app.waitUntil([&] { return window.channel(track).at("delay") == -12.5; }));
		CHECK(window.shows(field, "-12.5"));
		CHECK(window.historyPosition() == before + 1);
		CHECK(window.call("history.get").at("steps").back().at("action") == "Change Delay");
		// Beyond the range: its end.
		window.type(field, "3000");
		REQUIRE(window.app.waitUntil([&] { return window.channel(track).at("delay") == 2000.0; }));
		// Another client's change, and undo.
		window.call("channel.set", {{"channel", window.channel(track).at("id")}, {"delay", 7.25}});
		CHECK(window.shows(field, "7.25"));
		window.call("history.undo");
		CHECK(window.shows(field, "2000"));
	}
	window.list.select({group});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Group"));
	CHECK(window.app.waitUntil([&] { return hasClass(window.app, row, "unavailable"); }));
}

TEST_CASE("the inspector shows the selected track, and its controls change the track's channel", "[ui]")
{
	Window window;
	CHECK(hasClass(window.app, ".inspector", "empty"));
	const uint64_t group = window.addTrack({{"type", "group"}, {"name", "Drums"}});
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	const uint64_t marker = window.addTrack({{"type", "marker"}});
	const uint64_t vca = window.addTrack({{"type", "vca"}, {"name", "Strings"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 4; }));
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	CHECK_FALSE(hasClass(window.app, ".inspector", "empty"));
	for (const char* section : {"basics", "routing", "inserts", "notepad"})
		CHECK(elements(window.app, ".inspector [sections=inspector] > [section=" + std::string(section) + "]").size() ==
			1);

	// Basics: the switches, volume and pan.
	for (const char* control : {"mute", "solo", "record", "monitor"})
	{
		INFO(control);
		const std::string key = std::string(control) == "record" ? "recordEnable" : control;
		const std::string button = ".inspector button[control=" + std::string(control) + "]";
		window.click(button);
		REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at(key) == true; }));
		REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, button, "checked"); }));
		window.call("channel.set", {{"channel", window.channel(audio).at("id")}, {key, false}});
		REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, button, "checked"); }));
	}
	// Switch Time Base (p. 229): checked when the track is linear.
	const std::string timeBase = ".inspector button[control=timeBase]";
	CHECK_FALSE(hasClass(window.app, timeBase, "unavailable"));
	window.click(timeBase);
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", audio).at("timeBase") == "linear"; }));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, timeBase, "checked"); }));
	window.call("track.set", {{"track", audio}, {"timeBase", "musical"}});
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, timeBase, "checked"); }));
	window.type(".inspector valuefield[control=volume]", "-6");
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("volume") == -6.0; }));
	CHECK(window.shows(".inspector valuefield[control=volume]", "-6")); // whatever the C locale is
	window.type(".inspector valuefield[control=pan]", "-50");
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("pan") == -0.5; }));

	// Routing: the output from another client shows; one chosen in the drop-down list goes to the engine.
	const uint64_t groupChannel = window.channel(group).at("id").get<uint64_t>();
	window.call("channel.set", {{"channel", window.channel(audio).at("id")}, {"output", groupChannel}});
	REQUIRE(window.shows(".inspector select[control=output]", std::to_string(groupChannel)));
	window.click(".inspector select[control=output]");
	window.app.ui().key(std::nullopt, "Up");
	window.click(".inspector select[control=output]");
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("output") != groupChannel; }));
	const std::string inputs = ".inspector select[control=input]";
	const std::string input = std::to_string(window.channel(audio).at("input").get<uint64_t>());
	CHECK(attribute(window.app, inputs, "value") == input);

	// A mono track also takes one channel of the stereo input bus (reference manual p. 472), a stereo one doesn't.
	const auto offered = [&]
	{
		std::vector<std::string> texts;
		for (const Json& option : test::selectOptions(window.app, inputs))
			if (option.at("value").get<std::string>().rfind(input, 0) == 0)
				texts.push_back(option.at("text").get<std::string>());
		return texts;
	};
	CHECK(offered() == std::vector<std::string>{"Stereo In"});
	window.call("channel.set", {{"channel", window.channel(audio).at("id")}, {"format", "mono"}});
	REQUIRE(window.app.waitUntil(
		[&] { return offered() == std::vector<std::string>{"Stereo In", "Stereo In - Left", "Stereo In - Right"}; }));
	window.click(inputs);
	window.app.ui().key(std::nullopt, "Down");
	window.app.ui().key(std::nullopt, "Down");
	window.click(inputs);
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("inputChannel") == 1; }));
	CHECK(window.channel(audio).at("input") == std::stoull(input));
	window.call("channel.set", {{"channel", window.channel(audio).at("id")}, {"inputChannel", 0}});
	REQUIRE(window.shows(inputs, input + ":0"));

	// Inserts: the slots, the loaded one marked when bypassed.
	const uint64_t slot =
		window.call("plugin.insert", {{"channel", window.channel(audio).at("id")}, {"plugin", "builtin:eq"}})
			.at("slot")
			.at("id")
			.get<uint64_t>();
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, ".inspector .insert:not(.empty)").size() == 1; }));
	window.call("plugin.set", {{"slot", slot}, {"bypass", true}});
	CHECK(window.app.waitUntil([&] { return hasClass(window.app, ".inspector .insert[slot=0]", "bypassed"); }));

	// The notepad: what is typed is the channel's notes once the field loses the focus.
	window.click(".inspector textarea.notepad");
	window.app.ui().text(std::nullopt, "Double the chorus");
	window.app.ui().key(std::nullopt, "Escape");
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("notes") == "Double the chorus"; }));

	// The name.
	window.type(".inspector textdisplay.inspector-name", "Lead");
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", audio).at("name") == "Lead"; }));

	// A section header opens and closes its section.
	window.click(".inspector [section=basics] .section-header");
	CHECK(hasClass(window.app, ".inspector [section=basics]", "collapsed"));
	window.click(".inspector [section=basics] .section-header");
	CHECK_FALSE(hasClass(window.app, ".inspector [section=basics]", "collapsed"));

	// Set up Sections, from the context menu: hiding a section hides it and keeps it in the user's layout.
	// From an empty area, not from a control or the notepad (p. 167).
	for (const char* control : {".inspector valuefield[control=volume]", ".inspector textarea.notepad"})
	{
		window.click(control, ui::MouseButton::Right);
		CHECK_FALSE(hasClass(window.app, "#inspector-setup", "open"));
	}
	window.click(".inspector [row=volume] .inspector-label", ui::MouseButton::Right);
	REQUIRE(hasClass(window.app, "#inspector-setup", "open"));
	window.click("#inspector-setup [setup-section=notepad]");
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, ".inspector [section=notepad]", "hidden"); }));
	CHECK(window.call("settings.get", {{"key", "ui.layout"}}).dump().find("notepad") != std::string::npos);
	// Show All shows it again (p. 167).
	if (!hasClass(window.app, "#inspector-setup", "open"))
		window.click(".inspector [row=volume] .inspector-label", ui::MouseButton::Right);
	window.click("#inspector-setup [setup-all]");
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, ".inspector [section=notepad]", "hidden"); }));
	// Escape closes the pane, which would cover the buttons below.
	window.app.ui().key(std::nullopt, "Escape");
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, "#inspector-setup", "open"); }));

	// Another track: the group has no input or record buttons, but switches its time base (pp. 179-180); a marker
	// track has no channel to show.
	window.list.select({group});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Drums"));
	CHECK(hasClass(window.app, ".inspector [row=input]", "unavailable"));
	CHECK(hasClass(window.app, ".inspector button[control=record]", "unavailable"));
	CHECK_FALSE(hasClass(window.app, timeBase, "unavailable"));
	window.click(timeBase);
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", group).at("timeBase") == "linear"; }));
	// A VCA fader track switches its time base too (p. 181).
	window.list.select({vca});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Strings"));
	CHECK_FALSE(hasClass(window.app, timeBase, "unavailable"));
	window.click(timeBase);
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", vca).at("timeBase") == "linear"; }));
	window.list.select({marker});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, ".inspector [section=basics]", "unavailable"); }));
	CHECK(hasClass(window.app, ".inspector [section=notepad]", "unavailable"));
}

TEST_CASE("the inspector's Pre, Equalizer and Strip sections show and change the channel strip", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	const uint64_t midi = window.addTrack({{"type", "midi"}, {"name", "Keys"}});
	const uint64_t vca = window.addTrack({{"type", "vca"}, {"name", "Strings"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 3; }));
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	const auto section = [](const std::string& name)
	{ return ".inspector [sections=inspector] > [section=" + name + "]"; };
	const auto control = [](const std::string& param) { return ".inspector [param=\"" + param + "\"]"; };
	for (const char* name : {"pre", "eq", "strip"})
	{
		CHECK(elements(window.app, section(name)).size() == 1);
		CHECK_FALSE(hasClass(window.app, section(name), "unavailable"));
	}
	// The sections start hidden and take part in Set up Sections (p. 167).
	for (const char* name : {"pre", "eq", "strip"})
		REQUIRE(hasClass(window.app, section(name), "hidden"));
	window.click(".inspector [row=volume] .inspector-label", ui::MouseButton::Right);
	REQUIRE(hasClass(window.app, "#inspector-setup", "open"));
	for (const char* name : {"pre", "eq", "strip"})
		CHECK(elements(window.app, "#inspector-setup [setup-section=" + std::string(name) + "]").size() == 1);
	for (const char* name : {"pre", "eq", "strip"})
	{
		window.click("#inspector-setup [setup-section=" + std::string(name) + "]");
		REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, section(name), "hidden"); }));
	}
	window.click("#inspector-setup [setup-section=pre]");
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, section("pre"), "hidden"); }));
	window.click("#inspector-setup [setup-section=pre]");
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, section("pre"), "hidden"); }));
	// Dragging one onto another reorders them in the pane and in the inspector.
	const auto sectionOrder = [&]
	{
		std::vector<std::string> order;
		for (const Json& each : elements(window.app, ".inspector [sections=inspector] > [section]"))
			order.push_back(each.at("attributes").at("section").get<std::string>());
		return order;
	};
	const auto before = sectionOrder();
	const auto preAt = std::find(before.begin(), before.end(), "pre");
	const auto stripAt = std::find(before.begin(), before.end(), "strip");
	REQUIRE(preAt != before.end());
	REQUIRE(stripAt != before.end());
	REQUIRE(preAt < stripAt);
	window.app.ui().drag(std::nullopt, {"#inspector-setup [setup-section=strip]", 0, std::nullopt},
		{"#inspector-setup [setup-section=pre]", 0, std::nullopt});
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const std::vector<std::string> order = sectionOrder();
			const auto moved = std::find(order.begin(), order.end(), "strip");
			const auto pre = std::find(order.begin(), order.end(), "pre");
			return moved != order.end() && pre != order.end() && moved < pre;
		}));
	window.app.ui().key(std::nullopt, "Escape");
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, "#inspector-setup", "open"); }));

	// The others collapsed, so that each of the channel strip's sections shows in full once it is open.
	for (const char* name : {"basics", "routing", "strip"})
		window.click(".inspector [section=" + std::string(name) + "] .section-header");
	const auto open = [&](const char* name)
	{
		if (hasClass(window.app, section(name), "collapsed"))
			window.click(section(name) + " .section-header");
		REQUIRE(!hasClass(window.app, section(name), "collapsed"));
	};
	const auto collapse = [&](const char* name) { window.click(section(name) + " .section-header"); };

	// Pre: toggles, a typed value, and the cut filters' slopes.
	open("pre");
	window.click(control("pre.phase"));
	window.click(control("pre.lowCut.on"));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json channel = window.channel(audio);
			return channel.at("pre").at("phase") == true && channel.at("pre").at("lowCut").at("on") == true;
		}));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, control("pre.phase"), "checked"); }));
	window.type(control("pre.gain"), "-6");
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("pre").at("gain") == -6.0; }));
	CHECK(attribute(window.app, control("pre.gain"), "value") == "-6");
	// A dragged value field is one undo step.
	const int64_t dragPosition = window.historyPosition();
	window.app.ui().drag(std::nullopt, {control("pre.gain"), 0, std::nullopt},
		{".inspector textdisplay.inspector-name", 0, std::nullopt});
	// The drag goes in more than one step, and one still waiting would bring the value back after the undo: wait
	// until the engine has the value the field shows.
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const auto gain = window.channel(audio).at("pre").at("gain").get<double>();
			const double shown = std::stod(attribute(window.app, control("pre.gain"), "value"));
			return gain > -6.0 && gain == Catch::Approx(shown).margin(0.001);
		}));
	CHECK(window.historyPosition() == dragPosition + 1);
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("pre").at("gain") == -6.0; }));
	REQUIRE(window.shows(control("pre.gain"), "-6"));
	window.click(control("pre.lowCut.slope"));
	window.app.ui().key(std::nullopt, "Down");
	window.click(control("pre.lowCut.slope"));
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("pre").at("lowCut").at("slope") == 24; }));
	CHECK(elements(window.app, control("pre.highCut.slope")).size() == 1);
	collapse("pre");

	// Equalizer: a band's switch, a wheel gesture as one undo step, and a band's type list.
	open("eq");
	window.click(control("eq.bands.3.on"));
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("eq").at("bands")[2].at("on") == true; }));
	const int64_t position = window.historyPosition();
	for (int turn = 0; turn < 3; ++turn)
		window.app.ui().wheel(std::nullopt, {control("eq.bands.3.gain"), 0, std::nullopt}, 0.0F, -1.0F);
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("eq").at("bands")[2].at("gain") > 0.0; }));
	CHECK(window.historyPosition() == position + 1);
	window.app.ui().move(std::nullopt, {section("eq") + " .section-header", 0, std::nullopt});
	window.click(control("eq.bands.4.type"));
	window.app.ui().key(std::nullopt, "Down");
	window.click(control("eq.bands.4.type"));
	REQUIRE(
		window.app.waitUntil([&] { return window.channel(audio).at("eq").at("bands")[3].at("type") == "highCut"; }));
	collapse("eq");

	// Strip: the compressor's switch and the limiter's values, sent by channel.set.
	open("strip");
	window.click(control("strip.compressor.on"));
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("strip").at("compressor").at("on") == true; }));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, control("strip.compressor.on"), "checked"); }));
	window.call("channel.set",
		{{"channel", window.channel(audio).at("id")}, {"strip", {{"limiter", {{"on", true}, {"threshold", -3.0}}}}}});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, control("strip.limiter.on"), "checked"); }));
	CHECK(attribute(window.app, control("strip.limiter.threshold"), "value") == "-3");
	// The controls of the tool that plays, and the header's strip preset menu (#3370).
	CHECK(!hasClass(window.app, control("strip.deEsser.threshold"), "unavailable"));
	CHECK(hasClass(window.app, control("strip.envelopeShaper.attack"), "unavailable"));
	window.call("channel.set",
		{{"channel", window.channel(audio).at("id")}, {"strip", {{"tools", {{"type", "envelopeShaper"}}}}}});
	REQUIRE(window.app.waitUntil(
		[&] { return !hasClass(window.app, control("strip.envelopeShaper.attack"), "unavailable"); }));
	CHECK(hasClass(window.app, control("strip.deEsser.threshold"), "unavailable"));
	CHECK(!hasClass(window.app, control("strip.compressor.threshold"), "unavailable"));
	window.call("channel.set",
		{{"channel", window.channel(audio).at("id")}, {"strip", {{"compressor", {{"type", "vintage"}}}}}});
	REQUIRE(window.app.waitUntil(
		[&] { return !hasClass(window.app, control("strip.vintageCompressor.attack"), "unavailable"); }));
	CHECK(hasClass(window.app, control("strip.compressor.threshold"), "unavailable"));
	window.type(control("strip.vintageCompressor.attack"), "0.5");
	REQUIRE(window.app.waitUntil(
		[&] { return window.channel(audio).at("strip").at("vintageCompressor").at("attack") == 0.5; }));
	window.type(control("strip.envelopeShaper.attack"), "6");
	REQUIRE(window.app.waitUntil(
		[&] { return window.channel(audio).at("strip").at("envelopeShaper").at("attack") == 6.0; }));
	CHECK(attribute(window.app, section("strip") + " .section-header", "strip-channel") ==
		window.channel(audio).at("id").dump());
	collapse("strip");

	// Another client's changes and undo show, including the choices.
	window.call("channel.set",
		{{"channel", window.channel(audio).at("id")}, {"pre", {{"gain", 6.5}, {"lowCut", {{"slope", 48}}}}},
			{"eq", {{"bands", {{{"band", 1}, {"type", "bell"}, {"frequency", 250.0}}}}}}});
	REQUIRE(window.app.waitUntil([&] { return attribute(window.app, control("pre.gain"), "value") == "6.5"; }));
	CHECK(attribute(window.app, control("pre.lowCut.slope"), "value") == "48");
	CHECK(attribute(window.app, control("eq.bands.1.type"), "value") == "bell");
	CHECK(attribute(window.app, control("eq.bands.1.frequency"), "value") == "250");
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("pre").at("gain") == -6.0; }));
	REQUIRE(window.app.waitUntil([&] { return attribute(window.app, control("pre.gain"), "value") == "-6"; }));
	CHECK(attribute(window.app, control("eq.bands.1.type"), "value") == "lowShelf");

	// MIDI and VCA channels have no channel strip sections.
	for (const uint64_t track : {midi, vca})
	{
		window.list.select({track});
		REQUIRE(window.shows(".inspector textdisplay.inspector-name", track == midi ? "Keys" : "Strings"));
		for (const char* name : {"pre", "eq", "strip"})
		{
			INFO(name);
			CHECK(hasClass(window.app, section(name), "unavailable"));
		}
	}
}

TEST_CASE("the inspector's Surround Pan section shows the panner's miniature and its speaker buttons", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	const uint64_t room = window.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	window.call("channel.set", {{"channel", window.channel(audio).at("id")}, {"output", room}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 1; }));
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	const std::string section = ".inspector [sections=inspector] > [section=surround]";
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, section).size() == 1; }));
	CHECK_FALSE(hasClass(window.app, section, "unavailable"));
	// It starts hidden; Set up Sections shows it (p. 167).
	CHECK(hasClass(window.app, section, "hidden"));
	window.click(".inspector [row=volume] .inspector-label", ui::MouseButton::Right);
	REQUIRE(hasClass(window.app, "#inspector-setup", "open"));
	window.click("#inspector-setup [setup-section=surround]");
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, section, "hidden"); }));
	window.app.ui().key(std::nullopt, "Escape");
	// The miniature (p. 820) with the destination's speakers around the room and the source's handle.
	const std::string view = section + " panner.inspector-panner";
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, view + " .panner-speaker").size() == 6; }));
	CHECK(elements(window.app, view + " .panner-handle").size() == 1);
	const uint64_t channel = window.channel(audio).at("id").get<uint64_t>();
	const auto channelJson = [&] { return window.find("channels", channel); };
	const auto soloOf = [&](const char* speaker)
	{
		return channelJson().value("speakerStates", Json::object()).value(speaker, Json::object()).value("solo", false);
	};
	const auto clickSpeaker = [&](const char* speaker, const std::vector<std::string>& modifiers)
	{
		const std::string selector = view + " .panner-speaker[speaker=" + speaker + "]";
		window.app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, modifiers);
		window.app.shell().step(std::chrono::milliseconds(0));
	};
	// The speaker buttons (p. 829): click solos, Shift-click mutes, Alt/Opt-click disables.
	clickSpeaker("C", {});
	REQUIRE(window.app.waitUntil([&] { return channelJson().at("speakerStates").at("C").at("solo") == true; }));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, view + " .panner-speaker[speaker=C]", "solo"); }));
	clickSpeaker("L", {"shift"});
	REQUIRE(window.app.waitUntil([&] { return channelJson().at("speakerStates").at("L").at("mute") == true; }));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, view + " .panner-speaker[speaker=L]", "muted"); }));
	clickSpeaker("R", {"alt"});
	REQUIRE(window.app.waitUntil([&] { return channelJson().at("speakerStates").at("R").at("disabled") == true; }));
	REQUIRE(
		window.app.waitUntil([&] { return hasClass(window.app, view + " .panner-speaker[speaker=R]", "disabled"); }));
	// Ctrl/Cmd-click solos this one alone: the others' solo goes off.
	clickSpeaker("Ls", {"ctrl"});
	REQUIRE(window.app.waitUntil([&] { return channelJson().at("speakerStates").at("Ls").at("solo") == true; }));
	REQUIRE(window.app.waitUntil([&] { return !soloOf("C"); }));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return !hasClass(window.app, view + " .panner-speaker[speaker=C]", "solo") &&
				hasClass(window.app, view + " .panner-speaker[speaker=Ls]", "solo");
		}));
	// A speaker that is soloed with others stays soloed on Ctrl/Cmd-click, and the others' solo goes off (p. 830).
	clickSpeaker("C", {});
	REQUIRE(window.app.waitUntil([&] { return soloOf("C") && soloOf("Ls"); }));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, view + " .panner-speaker[speaker=C]", "solo"); }));
	clickSpeaker("C", {"ctrl"});
	REQUIRE(window.app.waitUntil([&] { return soloOf("C") && !soloOf("Ls"); }));
	// In Object Mode the miniature shows the active speaker zones as small squares around the pan field (p. 854).
	CHECK(elements(window.app, view + " .panner-zone.active").empty());
	window.call("adm.createFromTracks", {{"tracks", {audio}}});
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, view + " .panner-zone.active").size() == 4; }));
	window.call("channel.set", {{"channel", channel}, {"surround", {{"objectZones", {"front"}}}}});
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return hasClass(window.app, view + " .panner-zone[objectzone=front]", "active") &&
				!hasClass(window.app, view + " .panner-zone[objectzone=rear]", "active");
		}));
	// A double click on a speaker button doesn't open the panner's window: two clicks there solo it and take the
	// solo back, without the window.
	const size_t windowsBefore = window.app.shell().windows().size();
	window.app.ui().click(
		std::nullopt, {view + " .panner-speaker[speaker=C]", 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.app.shell().windows().size() == windowsBefore);
	// A double click between the handle and the buttons, on the view itself, opens the panner's window (p. 815).
	window.app.ui().click(std::nullopt, {view, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	REQUIRE(window.app.waitUntil([&] { return window.app.shell().windows().size() == windowsBefore + 1; }));
	// Without the surround panner, on a MIDI track, the section is unavailable.
	const uint64_t midi = window.addTrack({{"type", "midi"}, {"name", "Keys"}});
	window.list.select({midi});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, section, "unavailable"); }));
}

TEST_CASE("the inspector's Inserts section selects effects with search and favorites, and bypasses, deactivates and "
		  "removes them",
	"[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 1; }));
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	CHECK_FALSE(hasClass(window.app, ".inspector [section=inserts]", "unavailable"));
	const auto slots = [&] { return window.channel(audio).at("slots"); };
	const auto listed = [&]
	{ return window.call("plugin.list", {{"channel", window.channel(audio).at("id")}}).at("slots"); };
	const std::string first = ".inspector [section=inserts] .insert[slot=0]";

	// All sixteen slots show; an empty one offers the effect selector (reference manual p. 544), which lists the
	// effects, not the instruments.
	CHECK(elements(window.app, ".inspector [section=inserts] .insert").size() == 16);
	CHECK(hasClass(window.app, first, "empty"));
	CHECK(element(window.app, first + " .insert-name").at("text") == "1");
	window.click(first + " .insert-name");
	REQUIRE(hasClass(window.app, "#inspector-effect-menu", "open"));
	CHECK(!elements(window.app, "#inspector-effect-menu menuitem[effect=\"builtin:eq\"]").empty());
	CHECK(!elements(window.app, "#inspector-effect-menu menuitem[effect=\"builtin:gainPan\"]").empty());
	CHECK(elements(window.app, "#inspector-effect-menu menuitem[effect=\"builtin:testSynth\"]").empty());

	// The search leaves out the effects whose name doesn't have the text, in any case.
	window.click("#inspector-effect-menu input.insert-search");
	window.app.ui().text(std::nullopt, "GAIN");
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(hasClass(window.app, "#inspector-effect-menu menuitem[effect=\"builtin:eq\"]", "hidden"));
	CHECK_FALSE(hasClass(window.app, "#inspector-effect-menu menuitem[effect=\"builtin:gainPan\"]", "hidden"));
	for (int i = 0; i < 4; ++i)
		window.app.ui().key(std::nullopt, "Backspace");
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK_FALSE(hasClass(window.app, "#inspector-effect-menu menuitem[effect=\"builtin:eq\"]", "hidden"));

	// A star marks a favorite, which the selector lists under Favorites, without inserting anything (p. 563).
	window.click("#inspector-effect-menu menuitem[effect=\"builtin:eq\"] .effect-favorite");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("settings.get", {{"key", "ui.effectFavorites"}}).at("value").size() == 1; }));
	CHECK(window.call("settings.get", {{"key", "ui.effectFavorites"}}).at("value")[0] == "builtin:eq");
	CHECK(slots().empty());
	CHECK(hasClass(window.app, "#inspector-effect-menu", "open"));
	REQUIRE(
		window.app.waitUntil([&] { return !elements(window.app, "#inspector-effect-menu .effect-header").empty(); }));
	CHECK(hasClass(window.app, "#inspector-effect-menu menuitem[effect=\"builtin:eq\"]", "favorite"));
	// Clicking the star again takes the favorite away.
	window.click("#inspector-effect-menu menuitem[effect=\"builtin:eq\"] .effect-favorite");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("settings.get", {{"key", "ui.effectFavorites"}}).at("value").empty(); }));
	window.click("#inspector-effect-menu menuitem[effect=\"builtin:eq\"] .effect-favorite");
	REQUIRE(window.app.waitUntil(
		[&] { return window.call("settings.get", {{"key", "ui.effectFavorites"}}).at("value").size() == 1; }));

	// An effect chosen goes into the slot, active and not bypassed, and its control panel opens (pp. 544, 563).
	window.click("#inspector-effect-menu menuitem[effect=\"builtin:gainPan\"]");
	REQUIRE(window.app.waitUntil([&] { return slots().size() == 1; }));
	CHECK(listed()[0].at("plugin") == "builtin:gainPan");
	CHECK(listed()[0].at("active") == true);
	CHECK(listed()[0].at("bypass") == false);
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, first, "empty"); }));
	CHECK(element(window.app, first + " .insert-name").at("text") == "Gain and pan");
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, first, "open"); }));
	// Its parameters show, and a change in one goes to the engine (parameter.set).
	const std::string gain = first + " valuefield[control=inserts-0-parameter-0]";
	REQUIRE(window.app.waitUntil([&] { return !elements(window.app, gain).empty(); }));
	window.type(gain, "-6");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json parameters = window.call("plugin.get", {{"slot", slots()[0]}}).at("slot").at("parameters");
			return std::any_of(parameters.begin(), parameters.end(),
				[](const Json& each) { return each.at("parameter") == 0 && each.at("value") == -6.0; });
		}));

	// Bypass and deactivate (pp. 547-548): the slot says so.
	window.click(first + " button[control=inserts-0-bypass]");
	REQUIRE(window.app.waitUntil([&] { return listed()[0].at("bypass") == true; }));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, first, "bypassed"); }));
	window.click(first + " button[control=inserts-0-active]");
	REQUIRE(window.app.waitUntil([&] { return listed()[0].at("active") == false; }));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, first, "inactive"); }));
	window.click(first + " button[control=inserts-0-active]");
	REQUIRE(window.app.waitUntil([&] { return listed()[0].at("active") == true; }));

	// A click on the loaded slot's name closes and opens its control panel, as the edit button does.
	window.click(first + " .insert-name");
	CHECK_FALSE(hasClass(window.app, first, "open"));
	window.click(first + " .insert-edit");
	CHECK(hasClass(window.app, first, "open"));

	// An empty row past the first free one takes the effect at the end of the packed slot list: the engine
	// refuses the row's own index as plugin.insert's index.
	window.click(".inspector [section=inserts] .insert[slot=5] .insert-name");
	REQUIRE(hasClass(window.app, "#inspector-effect-menu", "open"));
	CHECK(elements(window.app, "#inspector-effect-menu menuitem.no-effect").empty()); // no effect to remove yet
	window.click("#inspector-effect-menu menuitem[effect=\"builtin:eq\"]");
	REQUIRE(window.app.waitUntil([&] { return slots().size() == 2; }));
	CHECK(listed()[0].at("plugin") == "builtin:gainPan");
	CHECK(listed()[1].at("plugin") == "builtin:eq"); // at the end, not in row 5
	// The inspector shows both slots before the next menu acts on one of them.
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, ".inspector .insert:not(.empty)").size() == 2; }));
	const std::string second = ".inspector [section=inserts] .insert[slot=1] .insert-name";
	const std::string eqName = element(window.app, second).at("text").get<std::string>();

	// A loaded slot's selector replaces its effect in one undo step, and offers No Effect to remove it (p. 548).
	window.click(".inspector [section=inserts] .insert[slot=1] .insert-name", ui::MouseButton::Right);
	REQUIRE(hasClass(window.app, "#inspector-insert-menu", "open"));
	CHECK_FALSE(element(window.app, "#inspector-insert-menu .insert-menu-remove")
			.value("attributes", Json::object())
			.contains("disabled"));
	window.click("#inspector-insert-menu .insert-menu-select");
	REQUIRE(hasClass(window.app, "#inspector-effect-menu", "open"));
	CHECK(!elements(window.app, "#inspector-effect-menu menuitem.no-effect").empty());
	window.click("#inspector-effect-menu menuitem[effect=\"builtin:gainPan\"]");
	REQUIRE(window.app.waitUntil([&] { return listed()[1].at("plugin") == "builtin:gainPan"; }));
	CHECK(slots().size() == 2); // replaced in its slot, not pushed down
	// The inspector shows each change before its undo: a menu opened on the view from before the change would act on
	// a slot that the view after it no longer has.
	REQUIRE(window.app.waitUntil([&] { return element(window.app, second).at("text") != eqName; }));
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return listed()[1].at("plugin") == "builtin:eq"; }));
	CHECK(slots().size() == 2); // one undo step brought the replaced effect back

	// No Effect in a loaded slot's selector removes its effect (p. 548); the inspector shows the effect back after
	// the undo first, so its context menu sees the second slot loaded.
	REQUIRE(window.app.waitUntil([&] { return element(window.app, second).at("text") == eqName; }));
	window.click(".inspector [section=inserts] .insert[slot=1] .insert-name", ui::MouseButton::Right);
	REQUIRE(hasClass(window.app, "#inspector-insert-menu", "open"));
	window.click("#inspector-insert-menu .insert-menu-select");
	REQUIRE(hasClass(window.app, "#inspector-effect-menu", "open"));
	window.click("#inspector-effect-menu menuitem.no-effect");
	REQUIRE(window.app.waitUntil([&] { return slots().size() == 1; }));
	CHECK(listed()[0].at("plugin") == "builtin:gainPan");
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, ".inspector .insert:not(.empty)").size() == 1; }));
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return slots().size() == 2 && listed()[1].at("plugin") == "builtin:eq"; }));

	// The slot's context menu removes the insert as well; the inspector shows both slots after the undo first.
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, ".inspector .insert:not(.empty)").size() == 2; }));
	window.click(".inspector [section=inserts] .insert[slot=1] .insert-name", ui::MouseButton::Right);
	REQUIRE(hasClass(window.app, "#inspector-insert-menu", "open"));
	window.click("#inspector-insert-menu .insert-menu-remove");
	REQUIRE(window.app.waitUntil([&] { return slots().size() == 1; }));
	CHECK(listed()[0].at("plugin") == "builtin:gainPan");

	// An empty slot's context menu offers no removal; the inspector shows the one slot left first.
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, ".inspector .insert:not(.empty)").size() == 1; }));
	window.click(".inspector [section=inserts] .insert[slot=5] .insert-name", ui::MouseButton::Right);
	REQUIRE(hasClass(window.app, "#inspector-insert-menu", "open"));
	CHECK(element(window.app, "#inspector-insert-menu .insert-menu-remove")
			.value("attributes", Json::object())
			.contains("disabled"));
	window.app.ui().key(std::nullopt, "Escape");
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, "#inspector-insert-menu", "open"); }));
}

TEST_CASE(
	"the inspector's insert rows split a slot's stereo output to two mono tracks and choose their destinations", "[ui]")
{
	Window window;
	const uint64_t vox = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	const uint64_t left = window.addTrack({{"type", "group"}, {"name", "Left"}, {"format", "mono"}});
	const uint64_t right = window.addTrack({{"type", "audio"}, {"name", "Right"}, {"format", "mono"}});
	window.addTrack({{"type", "audio"}, {"name", "Wide"}}); // stereo: no split destination
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 4; }));
	window.list.select({vox});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	const Json voxChannel = window.channel(vox).at("id");
	const Json leftChannel = window.channel(left).at("id");
	const Json rightChannel = window.channel(right).at("id");
	const Json slot =
		window.call("plugin.insert", {{"channel", voxChannel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	const auto listed = [&] { return window.call("plugin.list", {{"channel", voxChannel}}).at("slots"); };
	REQUIRE(window.app.waitUntil([&] { return listed().size() == 1; }));
	const std::string row = ".inspector [section=inserts] .insert[slot=0]";
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, row, "empty"); }));
	const std::string toggle = row + " button[control=inserts-0-split]";
	const std::string leftSelect = row + " select[control=inserts-0-split-left]";
	const std::string rightSelect = row + " select[control=inserts-0-split-right]";
	REQUIRE(window.app.waitUntil([&] { return elements(window.app, toggle).size() == 1; }));

	// Off by default: the toggle is unchecked, the row has no split, and the destination lists are disabled. They
	// offer the project's mono tracks only, not the stereo ones and not the slot's own channel; an empty slot's row
	// has none at all.
	CHECK(!hasClass(window.app, row, "split"));
	CHECK(!element(window.app, toggle).at("attributes").contains("checked"));
	CHECK(element(window.app, leftSelect).at("attributes").contains("disabled"));
	const Json options = test::selectOptions(window.app, leftSelect);
	REQUIRE(options.size() == 2);
	CHECK(options[0].at("value") == leftChannel.dump());
	CHECK(options[0].at("text") == "Left");
	CHECK(options[1].at("value") == rightChannel.dump());
	CHECK(options[1].at("text") == "Right");
	CHECK(std::none_of(options.begin(), options.end(),
		[](const Json& option) { return option.at("text") == "Wide" || option.at("text") == "Vox"; }));
	// An empty slot has no split row: the class hides it, and the DOM tree reports it invisible.
	const std::string emptySplit = ".inspector [section=inserts] .insert[slot=1] .insert-split";
	CHECK(hasClass(window.app, emptySplit, "unavailable"));
	CHECK(element(window.app, emptySplit).at("visible") == false);
	CHECK(element(window.app, row + " .insert-split").at("visible") == true);

	// Turning the split on sends plugin.set with the two mono destinations, one per side, and the row shows it.
	window.click(toggle);
	REQUIRE(window.app.waitUntil([&] { return listed()[0].contains("split"); }));
	CHECK(listed()[0].at("split") == Json{{"left", leftChannel}, {"right", rightChannel}});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, row, "split"); }));
	CHECK(element(window.app, toggle).at("attributes").contains("checked"));
	CHECK(!element(window.app, leftSelect).at("attributes").contains("disabled"));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return test::selectedOption(window.app, leftSelect) == "Left" &&
				test::selectedOption(window.app, rightSelect) == "Right";
		}));

	// Choosing another destination for one side keeps the other; both sides may go to one track, which then carries
	// their sum.
	window.choose(rightSelect, leftChannel.dump());
	REQUIRE(window.app.waitUntil(
		[&] { return listed()[0].at("split") == Json{{"left", leftChannel}, {"right", leftChannel}}; }));
	REQUIRE(window.app.waitUntil([&] { return test::selectedOption(window.app, rightSelect) == "Left"; }));
	window.choose(leftSelect, rightChannel.dump());
	REQUIRE(window.app.waitUntil(
		[&] { return listed()[0].at("split") == Json{{"left", rightChannel}, {"right", leftChannel}}; }));
	REQUIRE(window.app.waitUntil([&] { return test::selectedOption(window.app, leftSelect) == "Right"; }));

	// A choice keeps the other side as the engine has it, also while that side's list still shows an older one: the
	// engine changes the right side, and the choice for the left comes before the window has heard of it.
	window.call("plugin.set", {{"slot", slot}, {"split", {{"right", rightChannel}}}});
	Rml::Context& context = window.app.main().context();
	for (int i = 0; i < context.GetNumDocuments(); ++i)
		if (auto* select =
				dynamic_cast<Rml::ElementFormControlSelect*>(context.GetDocument(i)->QuerySelector(leftSelect)))
			select->SetValue(leftChannel.dump());
	REQUIRE(window.app.waitUntil([&] { return listed()[0].at("split").at("left") == leftChannel; }));
	CHECK(listed()[0].at("split") == Json{{"left", leftChannel}, {"right", rightChannel}});
	REQUIRE(window.app.waitUntil([&] { return test::selectedOption(window.app, rightSelect) == "Right"; }));

	// Turning the split off sends split null: the slot's own stereo output plays on its channel again.
	window.click(toggle);
	REQUIRE(window.app.waitUntil([&] { return !listed()[0].contains("split"); }));
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, row, "split"); }));
	CHECK(!element(window.app, toggle).at("attributes").contains("checked"));
	CHECK(element(window.app, leftSelect).at("attributes").contains("disabled"));

	// A destination whose audio would come back to the slot's channel leaves the lists: Vox records the Left track,
	// so its audio comes back to it.
	window.call("channel.set", {{"channel", voxChannel}, {"input", leftChannel}});
	REQUIRE(window.app.waitUntil([&] { return test::selectOptions(window.app, leftSelect).size() == 1; }));
	CHECK(test::selectOptions(window.app, leftSelect)[0].at("value") == rightChannel.dump());
	window.call("channel.set", {{"channel", voxChannel}, {"input", 0}});
	REQUIRE(window.app.waitUntil([&] { return test::selectOptions(window.app, leftSelect).size() == 2; }));

	// Each change is one undo step.
	const int64_t position = window.historyPosition();
	window.click(toggle);
	REQUIRE(window.app.waitUntil([&] { return listed()[0].contains("split"); }));
	CHECK(window.historyPosition() == position + 1);
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return !listed()[0].contains("split"); }));
	window.call("history.redo");
	REQUIRE(window.app.waitUntil([&] { return listed()[0].contains("split"); }));

	// A removed destination turns the split off, and the row follows.
	window.call("plugin.set", {{"slot", slot}, {"split", {{"left", leftChannel}, {"right", rightChannel}}}});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, row, "split"); }));
	window.call("track.remove", {{"track", left}});
	REQUIRE(window.app.waitUntil([&] { return !listed()[0].contains("split"); }));
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, row, "split"); }));
	CHECK(!element(window.app, toggle).at("attributes").contains("checked"));
}

TEST_CASE("the inspector's insert effect selector leaves out the effects the plugin manager doesn't offer, while a "
		  "loaded slot keeps its name and panel",
	"[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 1; }));
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	REQUIRE(window.app.waitUntil(
		[&] { return elements(window.app, ".inspector [section=inserts] .insert").size() == 16; }));
	const auto slots = [&] { return window.channel(audio).at("slots"); };
	const std::string first = ".inspector [section=inserts] .insert[slot=0]";
	const std::string second = ".inspector [section=inserts] .insert[slot=1]";

	// The EQ goes into the first slot: its name and control panel show.
	window.click(first + " .insert-name");
	REQUIRE(hasClass(window.app, "#inspector-effect-menu", "open"));
	window.click("#inspector-effect-menu menuitem[effect=\"builtin:eq\"]");
	REQUIRE(window.app.waitUntil([&] { return slots().size() == 1; }));
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, first, "empty"); }));
	CHECK(element(window.app, first + " .insert-name").at("text") == "Parametric EQ");
	REQUIRE(window.app.waitUntil([&] { return !elements(window.app, first + " .insert-panel [control]").empty(); }));

	// Hidden through the plugin manager, the EQ leaves an empty slot's open selector (processor.list marks it
	// unoffered), while the loaded slot keeps its name and panel.
	window.click(second + " .insert-name");
	REQUIRE(hasClass(window.app, "#inspector-effect-menu", "open"));
	CHECK(!elements(window.app, "#inspector-effect-menu menuitem[effect=\"builtin:eq\"]").empty());
	window.call("plugins.setHidden", {{"plugin", "builtin:eq"}, {"hidden", true}});
	REQUIRE(window.app.waitUntil(
		[&] { return elements(window.app, "#inspector-effect-menu menuitem[effect=\"builtin:eq\"]").empty(); }));
	CHECK(!elements(window.app, "#inspector-effect-menu menuitem[effect=\"builtin:gainPan\"]").empty());
	CHECK(element(window.app, first + " .insert-name").at("text") == "Parametric EQ");
	CHECK(!elements(window.app, first + " .insert-panel [control]").empty());

	// Shown again, the open selector lists it again.
	window.call("plugins.setHidden", {{"plugin", "builtin:eq"}, {"hidden", false}});
	REQUIRE(window.app.waitUntil(
		[&] { return !elements(window.app, "#inspector-effect-menu menuitem[effect=\"builtin:eq\"]").empty(); }));
	window.app.ui().key(std::nullopt, "Escape");
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, "#inspector-effect-menu", "open"); }));
}

TEST_CASE("the inspector's setup pane saves and recalls presets, and Reset All brings the default order back", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 1; }));
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	ui::Docking& docking = window.app.appUi().docking();
	const std::vector<std::string> defaults = docking.sections("project", "inspector");
	REQUIRE(defaults.size() > 1);
	const auto openPane = [&window]
	{
		if (!hasClass(window.app, "#inspector-setup", "open"))
			window.click(".inspector [row=volume] .inspector-label", ui::MouseButton::Right);
		REQUIRE(hasClass(window.app, "#inspector-setup", "open"));
	};
	const auto notepadHidden = [&window] { return hasClass(window.app, ".inspector [section=notepad]", "hidden"); };

	// The notepad hidden and the last section first.
	openPane();
	window.click("#inspector-setup [setup-section=notepad]");
	REQUIRE(window.app.waitUntil(notepadHidden));
	docking.moveSection("project", "inspector", defaults.back(), defaults.front());
	const std::vector<std::string> moved = docking.sections("project", "inspector");
	REQUIRE(moved.front() == defaults.back());

	// Save Preset, whose OK waits for a name.
	openPane();
	window.click("#inspector-setup [setup-preset-save]");
	REQUIRE(window.app.waitUntil([&window] { return !elements(window.app, "#setup-preset-name").empty(); }));
	CHECK(elements(window.app, "#setup-preset-ok").at(0).at("attributes").contains("disabled"));
	window.click("#setup-preset-name");
	window.app.ui().text(std::nullopt, "Lean");
	REQUIRE(window.app.waitUntil(
		[&window] { return !elements(window.app, "#setup-preset-ok").at(0).at("attributes").contains("disabled"); }));
	window.click("#setup-preset-ok");
	REQUIRE(window.app.waitUntil([&window]
		{ return window.call("settings.get", {{"key", "ui.setupPresets"}}).at("value").contains("inspector"); }));

	// Reset All: the default order and sections.
	openPane();
	window.click("#inspector-setup [setup-reset]");
	REQUIRE(window.app.waitUntil([&] { return !notepadHidden(); }));
	CHECK(docking.sections("project", "inspector") == defaults);

	// The preset brings its order and hidden sections back.
	openPane();
	window.click("#inspector-setup [setup-preset=Lean]");
	REQUIRE(window.app.waitUntil(notepadHidden));
	CHECK(docking.sections("project", "inspector") == moved);
}

TEST_CASE("the info line's setup pane shows, hides and orders its fields, with presets, Show All and Reset All", "[ui]")
{
	Window window;
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t part = window.addPart(midi, 4 * g_quarter, 4 * g_quarter, "Intro");
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 1; }));
	window.display.select({part});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Intro"));
	ui::Docking& docking = window.app.appUi().docking();
	const std::vector<std::string> defaults = docking.sections("project", "infoLine");
	CHECK(defaults ==
		std::vector<std::string>{"name", "start", "end", "length", "topTrack", "bottomTrack", "pitch", "volume",
			"invertPhase", "mute", "lock", "extension", "transpose", "velocity", "releaseVelocity", "channel",
			"articulations", "rootKey", "globalTranspose", "chord", "voicing", "scaleRoot", "scaleType", "value",
			"terminator", "clickPattern"});
	const auto openPane = [&window]
	{
		if (!hasClass(window.app, "#info-line-setup", "open"))
			window.click("#info-line [info-field=name] .info-label", ui::MouseButton::Right);
		REQUIRE(hasClass(window.app, "#info-line-setup", "open"));
	};
	const auto muteHidden = [&window] { return hasClass(window.app, "#info-line [section=mute]", "hidden"); };

	// Hidden, a field stays hidden when the info line shows the selection again, which makes it available.
	openPane();
	CHECK(elements(window.app, "#info-line-setup [setup-section]").size() == defaults.size());
	window.click("#info-line-setup [setup-section=mute]");
	REQUIRE(window.app.waitUntil(muteHidden));
	CHECK_FALSE(element(window.app, "#info-line button[field=mute]").at("visible").get<bool>());
	window.call("midiPart.set", {{"part", part}, {"name", "Verse"}});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Verse"));
	CHECK(muteHidden());
	CHECK_FALSE(hasClass(window.app, "#info-line [section=mute]", "unavailable"));
	// A field the selection doesn't have stays unavailable when Show All shows every section.
	openPane();
	window.click("#info-line-setup [setup-all]");
	REQUIRE(window.app.waitUntil([&] { return !muteHidden(); }));
	CHECK(element(window.app, "#info-line button[field=mute]").at("visible").get<bool>());
	CHECK_FALSE(element(window.app, "#info-line valuefield[field=volume]").at("visible").get<bool>());

	// A preset with the mute hidden and the last field first.
	openPane();
	window.click("#info-line-setup [setup-section=mute]");
	REQUIRE(window.app.waitUntil(muteHidden));
	docking.moveSection("project", "infoLine", defaults.back(), defaults.front());
	const std::vector<std::string> moved = docking.sections("project", "infoLine");
	REQUIRE(moved.front() == defaults.back());
	openPane();
	window.click("#info-line-setup [setup-preset-save]");
	REQUIRE(window.app.waitUntil([&window] { return !elements(window.app, "#setup-preset-name").empty(); }));
	window.click("#setup-preset-name");
	window.app.ui().text(std::nullopt, "Short");
	REQUIRE(window.app.waitUntil(
		[&window] { return !elements(window.app, "#setup-preset-ok").at(0).at("attributes").contains("disabled"); }));
	window.click("#setup-preset-ok");
	REQUIRE(window.app.waitUntil([&window]
		{ return window.call("settings.get", {{"key", "ui.setupPresets"}}).at("value").contains("infoLine"); }));

	// Reset All, then the preset.
	openPane();
	window.click("#info-line-setup [setup-reset]");
	REQUIRE(window.app.waitUntil([&] { return !muteHidden(); }));
	CHECK(docking.sections("project", "infoLine") == defaults);
	openPane();
	window.click("#info-line-setup [setup-preset=Short]");
	REQUIRE(window.app.waitUntil(muteHidden));
	CHECK(docking.sections("project", "infoLine") == moved);
}

namespace
{
	// What the user sees of the project window's toolbar, measured at its visible buttons rather than at the sections'
	// boxes, which hold margins of their own and shrink to fit (#1050).
	struct ToolbarGaps
	{
		double inset = 0.0;    // from the toolbar's left edge to its first visible button
		double within = 0.0;   // between two buttons of one section
		double tightest = 0.0; // the smallest gap between two neighbouring buttons, negative where one covers the next
		double spacer = 0.0;   // the width of the spacer before the last place
		// From a section's last visible button to the first of the next one, except before the last place, which the
		// spacer widens.
		std::vector<double> between;
	};

	// Steps the shell first, unless step is false, to measure what the last step drew.
	ToolbarGaps toolbarGaps(Window& window, const std::vector<std::string>& order, bool step = true)
	{
		if (step)
			window.app.shell().step(std::chrono::milliseconds(0));
		ToolbarGaps result;
		result.tightest = 1.0e9;
		result.spacer = element(window.app, "#toolbar .spacer").at("box").at("width").get<double>();
		const double barLeft = element(window.app, "#toolbar").at("box").at("x").get<double>();
		double previousEnd = 0.0;
		bool anyShown = false;
		for (const std::string& name : order)
		{
			bool firstOfSection = true;
			for (const Json& button : elements(window.app, "#toolbar [section=" + name + "] button"))
			{
				if (!button.at("visible").get<bool>())
					continue;
				const double x = button.at("box").at("x").get<double>();
				if (!anyShown)
				{
					result.inset = x - barLeft;
				}
				else
				{
					result.tightest = std::min(result.tightest, x - previousEnd);
					if (!firstOfSection)
						result.within = x - previousEnd;
					else if (name != order.back())
						result.between.push_back(x - previousEnd);
				}
				firstOfSection = false;
				anyShown = true;
				previousEnd = x + button.at("box").at("width").get<double>();
			}
		}
		return result;
	}

	// Every gap between sections is the same and wider than one inside a section, and the first button stands as far
	// from the toolbar's edge as in the order `expected` measured, whichever sections stand where.
	void checkToolbarGaps(const ToolbarGaps& now, const ToolbarGaps& expected, double ratio)
	{
		REQUIRE(!now.between.empty());
		// 4 dp wider, which pixels round to less at small dp ratios: 3 against 2 pixels at 0.7, so wider by more than a
		// dp (#1239).
		CHECK(now.between.front() > now.within + ratio);
		// The boxes round their position and width each on its own, so a gap measures up to 1.5 pixels off: two equal
		// gaps differ by up to 2 (4.85 pixels each measure 4 to 6 at 0.97).
		for (const double gap : now.between)
			CHECK(std::abs(gap - now.between.front()) <= 2.0);
		CHECK(std::abs(now.inset - expected.inset) <= 1.0);
	}
}

TEST_CASE("the inspector's record and monitor buttons switch those of MIDI and instrument tracks", "[ui]")
{
	Window window;
	// Only the buttons switch them, not the selection.
	window.call("settings.set", {{"key", "editing.recordSelectedMidi"}, {"value", false}});
	const uint64_t midi = window.addTrack({{"type", "midi"}, {"name", "Keys"}});
	const uint64_t instrument = window.addTrack({{"type", "instrument"}, {"name", "Synth"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 2; }));
	for (const std::pair<uint64_t, const char*>& each : {std::pair{midi, "Keys"}, std::pair{instrument, "Synth"}})
	{
		const uint64_t track = each.first;
		const std::string name = each.second;
		window.list.select({track});
		REQUIRE(window.shows(".inspector textdisplay.inspector-name", name));
		for (const char* control : {"record", "monitor"})
		{
			INFO(name << " " << control);
			const std::string key = std::string(control) == "record" ? "recordEnable" : control;
			const std::string button = ".inspector button[control=" + std::string(control) + "]";
			const bool before = window.channel(track).at(key).get<bool>();
			window.click(button);
			REQUIRE(window.app.waitUntil([&] { return window.channel(track).at(key) == !before; }));
			REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, button, "checked") != before; }));
			window.call("channel.set", {{"channel", window.channel(track).at("id")}, {key, before}});
			REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, button, "checked") == before; }));
		}
	}
}

TEST_CASE("the inspector's Lock button switches the track's Lock", "[ui]")
{
	Window window;
	const std::vector<std::pair<const char*, const char*>> types = {
		{"audio", "Vox"}, {"instrument", "Synth"}, {"midi", "Keys"}, {"group", "Bus"}, {"effect", "Room"}};
	std::vector<uint64_t> tracks;
	tracks.reserve(types.size());
	for (const auto& [type, name] : types)
		tracks.push_back(window.addTrack({{"type", type}, {"name", name}}));
	const uint64_t vca = window.addTrack({{"type", "vca"}, {"name", "Fader"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == types.size() + 1; }));
	const std::string button = ".inspector button[control=lock]";
	const auto locked = [&window](uint64_t id)
	{
		const Json project = window.call("project.get");
		for (const Json& track : project.at("tracks"))
			if (track.at("id") == id)
				return track.at("lock").get<bool>();
		return false;
	};
	for (size_t i = 0; i < types.size(); ++i)
	{
		INFO(types[i].second);
		window.list.select({tracks[i]});
		REQUIRE(window.shows(".inspector textdisplay.inspector-name", types[i].second));
		CHECK(!hasClass(window.app, button, "unavailable"));
		CHECK(!hasClass(window.app, button, "checked"));
		window.click(button);
		REQUIRE(window.app.waitUntil([&] { return locked(tracks[i]); }));
		REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, button, "checked"); }));
		window.call("track.set", {{"track", tracks[i]}, {"lock", false}});
		REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, button, "checked"); }));
	}
	window.list.select({vca});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Fader"));
	CHECK(hasClass(window.app, button, "unavailable"));
}

TEST_CASE("the inspector's latency compensation button switches that of MIDI and instrument tracks", "[ui]")
{
	Window window;
	const uint64_t midi = window.addTrack({{"type", "midi"}, {"name", "Keys"}});
	const uint64_t instrument = window.addTrack({{"type", "instrument"}, {"name", "Synth"}});
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 3; }));
	const std::string button = ".inspector button[control=latencyCompensation]";
	for (const std::pair<uint64_t, const char*>& each : {std::pair{midi, "Keys"}, std::pair{instrument, "Synth"}})
	{
		const uint64_t track = each.first;
		const std::string name = each.second;
		window.list.select({track});
		REQUIRE(window.shows(".inspector textdisplay.inspector-name", name));
		const bool before = window.channel(track).at("latencyCompensation").get<bool>();
		window.click(button);
		REQUIRE(window.app.waitUntil([&] { return window.channel(track).at("latencyCompensation") == !before; }));
		REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, button, "checked") != before; }));
		window.call("channel.set", {{"channel", window.channel(track).at("id")}, {"latencyCompensation", before}});
		REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, button, "checked") == before; }));
	}
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	CHECK(hasClass(window.app, button, "unavailable"));
}

TEST_CASE("the inspector's Retrospective Recording menu inserts the track's buffer linearly or stacked, or empties it",
	"[ui]")
{
	// Reference manual pp. 354-356.
	Window window;
	const Json added = window.call("track.add", {{"type", "instrument"}, {"name", "Synth"}});
	const auto track = added.at("track").at("id").get<uint64_t>();
	const Json channel = added.at("channel").at("id");
	window.call("channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
	window.list.select({track});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Synth"));
	const auto play = [&](int pitch, int64_t from, int64_t to, int64_t frames)
	{
		const auto now = window.call("audio.get").at("position").get<int64_t>();
		window.call("midi.inject",
			{{"channel", channel},
				{"messages",
					{{{"position", now + from}, {"bytes", {0x90, pitch, 100}}},
						{{"position", now + to}, {"bytes", {0x80, pitch, 0}}}}}});
		window.call("audio.render", {{"frames", frames}});
	};
	// Insert as Cycle Recording is enabled once the track's buffer says it holds two cycle laps (#2067).
	const std::string cycleDisabled = "#inspector-retrospective-menu menuitem.retrospective-cycle[disabled]";
	const auto choose = [&](const std::string& item)
	{
		window.click(".inspector .inspector-retrospective");
		if (item == "retrospective-cycle")
			REQUIRE(window.app.waitUntil([&] { return elements(window.app, cycleDisabled).empty(); }));
		window.click("#inspector-retrospective-menu menuitem." + item);
	};
	const auto pitches = [&]
	{
		std::vector<std::vector<int64_t>> parts;
		const Json project = window.call("project.get");
		for (const Json& part : project.at("midiParts"))
		{
			parts.emplace_back();
			for (const Json& note : part.at("notes"))
				parts.back().push_back(note.at("pitch").get<int64_t>());
		}
		std::sort(parts.begin(), parts.end());
		return parts;
	};

	// Empty Retrospective Record Buffer, then Insert as Linear Recording: only what came after.
	play(60, 100, 1000, 2000);
	choose("retrospective-empty");
	play(62, 100, 1000, 2000);
	choose("retrospective-linear");
	REQUIRE(window.app.waitUntil([&] { return pitches() == std::vector<std::vector<int64_t>>{{62}}; }));
	// Without input from cycle laps it stays disabled, also once the answer is in (#2096).
	ui::EngineBinding& binding = window.app.appUi().binding();
	const auto answered = [&] { return binding.waiting("midi.getRetrospective") == 0; };
	play(63, 100, 1000, 2000);
	window.click(".inspector .inspector-retrospective");
	CHECK(window.call("midi.getRetrospective", {{"track", track}}).at("cycleLaps") == 0);
	REQUIRE(window.app.waitUntil(answered));
	CHECK(elements(window.app, cycleDisabled).size() == 1);
	window.click("#inspector-retrospective-menu menuitem.retrospective-empty");

	// Insert as Cycle Recording: a part per lap.
	window.call("transport.set", {{"left", 0}, {"right", 20000}, {"cycle", true}});
	window.call("transport.play");
	play(64, 5000, 8000, 20000);
	play(65, 5000, 8000, 10000);
	window.call("transport.stop");
	window.call("audio.render", {{"frames", 64}});
	// An answer from an earlier opening, here from before Empty Retrospective Record Buffer, doesn't enable it: the
	// answers come in together, without a step of the UI in between (#2096).
	const auto clickNow = [&](const std::string& selector)
	{ window.app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {}); };
	clickNow(".inspector .inspector-retrospective");
	clickNow("#inspector-retrospective-menu menuitem.retrospective-empty");
	clickNow(".inspector .inspector-retrospective");
	REQUIRE(window.app.waitUntil(answered));
	CHECK(window.call("midi.getRetrospective", {{"track", track}}).at("cycleLaps") == 0);
	CHECK(elements(window.app, cycleDisabled).size() == 1);
	window.app.ui().key(std::nullopt, "Escape");
	window.call("transport.play");
	play(64, 5000, 8000, 20000);
	play(65, 5000, 8000, 10000);
	window.call("transport.stop");
	window.call("audio.render", {{"frames", 64}});
	choose("retrospective-cycle");
	REQUIRE(window.app.waitUntil([&] { return pitches() == std::vector<std::vector<int64_t>>{{62}, {64}, {65}}; }));
	CHECK(elements(window.app, ".inspector .inspector-retrospective.unavailable").empty());
	window.list.select({window.addTrack({{"type", "audio"}})});
	CHECK(window.app.waitUntil(
		[&] { return hasClass(window.app, ".inspector .inspector-retrospective", "unavailable"); }));
}

TEST_CASE("the inspector's S solos exclusively and switches solo defeat, and its L listens", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	const uint64_t other = window.addTrack({{"type", "audio"}, {"name", "Bass"}});
	const uint64_t midi = window.addTrack({{"type", "midi"}, {"name", "Keys"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 3; }));
	window.call("channel.set", {{"channel", window.channel(other).at("id")}, {"solo", true}});
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	const std::string solo = ".inspector button[control=solo]";
	const auto clickWith = [&window](const std::string& selector, const char* modifier)
	{
		window.app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {modifier});
		window.app.shell().step(std::chrono::milliseconds(0));
	};

	// Ctrl-click solos exclusively; Alt-click and click and hold switch solo defeat, which S shows (reference manual
	// p. 466).
	clickWith(solo, "ctrl");
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("solo") == true; }));
	CHECK(window.channel(other).at("solo") == false);
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, solo, "checked"); }));
	clickWith(solo, "alt");
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, solo, "defeated"); }));
	CHECK(window.channel(audio).at("soloDefeat") == true);
	window.app.ui().press(std::nullopt, {solo, 0, std::nullopt}, ui::MouseButton::Left);
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->advance(1.0);
	window.app.ui().release(std::nullopt, {solo, 0, std::nullopt}, ui::MouseButton::Left);
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, solo, "defeated"); }));
	CHECK(window.channel(audio).at("soloDefeat") == false);
	CHECK(window.channel(audio).at("solo") == true);

	// L listens, on channels with audio.
	const std::string listen = ".inspector button[control=listen]";
	CHECK_FALSE(hasClass(window.app, listen, "unavailable"));
	window.click(listen);
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("listen") == true; }));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, listen, "checked"); }));
	window.call("channel.set", {{"channel", window.channel(audio).at("id")}, {"listen", false}});
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, listen, "checked"); }));
	window.list.select({midi});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	CHECK(hasClass(window.app, listen, "unavailable"));
}

TEST_CASE("the toolbar's state buttons deactivate all mute, solo and listen states", "[ui]")
{
	Window window;
	// CI's monitors can be too narrow for every toolbar section, so only the state buttons are shown.
	ui::Docking& docking = window.app.appUi().docking();
	for (const std::string& section : docking.sections("project", "toolbar"))
		docking.setSectionHidden("project", "toolbar", section, section != "states");
	const uint64_t audio = window.addTrack({{"type", "audio"}});
	const uint64_t other = window.addTrack({{"type", "audio"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 2; }));
	const auto lit = [&window](const std::string& state)
	{ return hasClass(window.app, "#toolbar button[deactivate=" + state + "]", "checked"); };
	const Json audioChannel = window.channel(audio).at("id");
	const Json otherChannel = window.channel(other).at("id");

	// They light up while any channel has their state, solo defeat counting as solo (reference manual p. 58).
	CHECK_FALSE(lit("solo"));
	window.call("channel.set", {{"channel", otherChannel}, {"soloDefeat", true}});
	REQUIRE(window.app.waitUntil([&] { return lit("solo"); }));
	window.call("channel.set", {{"channel", audioChannel}, {"solo", true}, {"mute", true}});
	window.call("channel.set", {{"channel", otherChannel}, {"listen", true}});
	REQUIRE(window.app.waitUntil([&] { return lit("mute") && lit("listen"); }));
	// A click turns the state off on every channel.
	for (const char* state : {"mute", "solo", "listen"})
		window.click(std::string("#toolbar button[deactivate=") + state + "]");
	REQUIRE(window.app.waitUntil([&] { return !lit("mute") && !lit("solo") && !lit("listen"); }));
	CHECK(window.channel(audio).at("mute") == false);
	CHECK(window.channel(audio).at("solo") == false);
	CHECK(window.channel(other).at("soloDefeat") == false);
	CHECK(window.channel(other).at("listen") == false);
}

TEST_CASE("the toolbar's setup pane shows, hides and orders its sections, with presets, Show All and Reset All", "[ui]")
{
	// 1300 dp is wide enough for every section, so the buttons are all in the clear.
	Window window(1300);
	ui::Docking& docking = window.app.appUi().docking();
	const std::vector<std::string> defaults = docking.sections("project", "toolbar");
	CHECK(defaults ==
		std::vector<std::string>{"constrainLatency", "tools", "automationMode", "autoScroll", "zoomPresets", "snap",
			"gridType", "quantize", "color", "nudge", "trackVisibility", "states", "rootKey", "midiRemote", "zones"});
	const auto openPane = [&window]
	{
		if (!hasClass(window.app, "#toolbar-setup", "open"))
			window.click("#toolbar", ui::MouseButton::Right);
		REQUIRE(hasClass(window.app, "#toolbar-setup", "open"));
	};
	const auto snapHidden = [&window] { return hasClass(window.app, "#toolbar [section=snap]", "hidden"); };
	// How far the last section of an order ends from the toolbar's right edge.
	const auto rightInset = [&window](const std::vector<std::string>& order)
	{
		window.app.shell().step(std::chrono::milliseconds(0));
		const Json bar = element(window.app, "#toolbar").at("box");
		const Json last = element(window.app, "#toolbar [section=" + order.back() + "]").at("box");
		return bar.at("x").get<double>() + bar.at("width").get<double>() - last.at("x").get<double>() -
			last.at("width").get<double>();
	};
	const double rightEdge = rightInset(defaults);
	const ToolbarGaps reference = toolbarGaps(window, defaults);
	const auto atEdges = [&](const std::vector<std::string>& order)
	{
		// Every place between sections has the same gap, whichever sections are in it, and the first button the same
		// distance from the toolbar's left edge, as the user sees them (#1050).
		const ToolbarGaps now = toolbarGaps(window, order);
		checkToolbarGaps(now, reference, window.app.main().dpRatio());
		CHECK(now.tightest >= 0.0);
		CHECK(now.spacer >= 1.0);
		CHECK(std::abs(rightInset(order) - rightEdge) <= 1.0);
		// The spacer stays before the last place, also where a wide toolbar leaves it no room.
		CHECK(element(window.app, "#toolbar .spacer + div").at("attributes").at("section") == order.back());
	};

	// Hiding a section hides its controls and keeps it in the user's layout; Show All shows it again.
	openPane();
	CHECK(elements(window.app, "#toolbar-setup [setup-section]").size() == defaults.size());
	window.click("#toolbar-setup [setup-section=snap]");
	REQUIRE(window.app.waitUntil(snapHidden));
	CHECK_FALSE(element(window.app, "#snap").at("visible").get<bool>());
	CHECK(window.call("settings.get", {{"key", "ui.layout"}})
			.at("value")
			.at("windows")
			.at("project")
			.contains("sections"));
	openPane();
	window.click("#toolbar-setup [setup-all]");
	REQUIRE(window.app.waitUntil([&] { return !snapHidden(); }));
	CHECK(element(window.app, "#snap").at("visible").get<bool>());

	// A preset with the snap hidden and the tools last.
	openPane();
	window.click("#toolbar-setup [setup-section=snap]");
	REQUIRE(window.app.waitUntil(snapHidden));
	docking.moveSection("project", "toolbar", defaults.front(), defaults.back());
	const std::vector<std::string> moved = docking.sections("project", "toolbar");
	REQUIRE(moved.back() == defaults.front());
	atEdges(moved); // the spacer stays in its place, so the sections still fill the toolbar from end to end
	openPane();
	window.click("#toolbar-setup [setup-preset-save]");
	REQUIRE(window.app.waitUntil([&window] { return !elements(window.app, "#setup-preset-name").empty(); }));
	window.click("#setup-preset-name");
	window.app.ui().text(std::nullopt, "Editing");
	REQUIRE(window.app.waitUntil(
		[&window] { return !elements(window.app, "#setup-preset-ok").at(0).at("attributes").contains("disabled"); }));
	window.click("#setup-preset-ok");
	REQUIRE(window.app.waitUntil([&window]
		{ return window.call("settings.get", {{"key", "ui.setupPresets"}}).at("value").contains("toolbar"); }));

	// Reset All, then the preset.
	openPane();
	window.click("#toolbar-setup [setup-reset]");
	REQUIRE(window.app.waitUntil([&] { return !snapHidden(); }));
	CHECK(docking.sections("project", "toolbar") == defaults);
	atEdges(defaults);
	openPane();
	window.click("#toolbar-setup [setup-preset=Editing]");
	REQUIRE(window.app.waitUntil(snapHidden));
	CHECK(docking.sections("project", "toolbar") == moved);
	atEdges(moved);

	// The quantize controls bring no gap of their own: first in the order they start as far from the left edge as the
	// tools do, and the other sections keep their gaps.
	openPane();
	window.click("#toolbar-setup [setup-reset]");
	REQUIRE(window.app.waitUntil([&] { return !snapHidden(); }));
	docking.moveSection("project", "toolbar", "quantize", defaults.front());
	const std::vector<std::string> quantizeFirst = docking.sections("project", "toolbar");
	REQUIRE(quantizeFirst.front() == "quantize");
	atEdges(quantizeFirst);
}

TEST_CASE("the toolbar's Nudge section nudges, and with Mod Move Left and Move Right nudge a range's contents", "[ui]")
{
	// Reference manual pp. 62-63, 257 (#2178). Hidden by default, as the setup pane shows it.
	Window window(1024);
	CHECK(hasClass(window.app, "#toolbar [section=nudge]", "hidden"));
	window.app.appUi().docking().setSectionHidden("project", "toolbar", "nudge", false);
	// First in the toolbar, so that it has room in a window as narrow as the CI runners' monitors.
	window.app.appUi().docking().moveSection("project", "toolbar", "nudge", "tools");
	const uint64_t track = window.addTrack({{"type", "midi"}});
	const uint64_t part = window.addPart(track, 4 * g_quarter, 4 * g_quarter, "Part");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return !hasClass(window.app, "#toolbar [section=nudge]", "hidden") &&
				!hasClass(window.app, "#toolbar [section=nudge]", "no-room");
		}));
	// The section's buttons come up after a click on the points to the right of the Nudge Settings (p. 62).
	window.click("#toolbar #nudge-show-buttons");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return !elements(window.app, "#toolbar button[nudge=edit.nudgeRight]").empty() &&
				element(window.app, "#toolbar button[nudge=edit.nudgeRight]").at("visible").get<bool>();
		}));
	const auto click = [&window](const char* button, const std::vector<std::string>& modifiers = {})
	{
		window.app.ui().click(std::nullopt, {std::string("#toolbar button[nudge=") + button + "]", 0, std::nullopt},
			ui::MouseButton::Left, 1, modifiers);
		window.app.shell().step(std::chrono::milliseconds(0));
	};

	// Move Right moves the selected part.
	window.display.select({part});
	click("edit.nudgeRight");
	REQUIRE(window.app.waitUntil([&] { return window.part(part).at("position") != 4 * g_quarter; }));
	const int64_t step = window.part(part).at("position").get<int64_t>() - (4 * g_quarter);
	CHECK(step > 0);

	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return window.part(part).at("position") == 4 * g_quarter; }));

	// With a range in the part, from 2.5 to 3 seconds, and Range Tool Splits Partly Selected Events, Mod and Move
	// Right move what lies in it, cut out of the part, and the range with it; Move Left moves the range alone. Both
	// take the nudge grid's step, a beat, while the snap grid's is a bar (p. 257).
	window.call("nudge.set", {{"linkToGrid", false}, {"format", "barsBeats"}, {"grid", "beat"}});
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.display.nudge().source == engine::NudgeGridSource::Own &&
				window.display.nudge().grids.at(static_cast<size_t>(engine::GridFormat::BarsBeats)) ==
				engine::GridType::Beat;
		}));
	window.call("settings.set", {{"key", "editing.rangeToolSplitsPartlySelectedEvents"}, {"value", true}});
	window.display.setTool(ui::Tool::RangeSelection);
	window.display.setRange(ui::RangeSelection{120000, 144000, {track}});
	window.app.shell().step(std::chrono::milliseconds(0));
	click("edit.nudgeRight", {"ctrl"});
	REQUIRE(window.app.waitUntil([&] { return window.call("project.get").at("midiParts").size() == 3; }));
	const int64_t moved = window.display.range().value_or(ui::RangeSelection{}).start;
	CHECK(moved == 144000); // a beat, 24000 samples at 120 BPM, not the snap grid's bar
	click("edit.nudgeLeft");
	REQUIRE(
		window.app.waitUntil([&] { return window.display.range().value_or(ui::RangeSelection{}).start == 120000; }));
	CHECK(window.call("project.get").at("midiParts").size() == 3);
}

// The points beside the Nudge Settings show the section's buttons, and the Nudge Settings' menu gives the nudge
// commands a snap grid of their own (#2206, reference manual pp. 62, 257-258, 267).
TEST_CASE(
	"the Nudge section's points show its buttons, and its settings menu gives the nudges a grid of their own", "[ui]")
{
	Window window(1024);
	window.app.appUi().docking().setSectionHidden("project", "toolbar", "nudge", false);
	window.app.appUi().docking().moveSection("project", "toolbar", "nudge", "tools");
	const uint64_t track = window.addTrack({{"type", "midi"}});
	const uint64_t part = window.addPart(track, 4 * g_quarter, 4 * g_quarter, "Part");
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return !hasClass(window.app, "#toolbar [section=nudge]", "hidden") &&
				!hasClass(window.app, "#toolbar [section=nudge]", "no-room") &&
				!elements(window.app, "#toolbar #nudge-commands").empty();
		}));
	const auto visible = [&window](const std::string& selector)
	{ return element(window.app, selector).at("visible").get<bool>(); };
	const auto nudge = [&window] { return window.call("nudge.get"); };
	const auto steps = [&window] { return elements(window.app, "#nudge-settings-menu > menuitem[nudge-grid]").size(); };

	// The points to the right of the Nudge Settings show the buttons, and hide them again.
	CHECK(!visible("#toolbar button[nudge=edit.nudgeRight]"));
	CHECK(visible("#toolbar #nudge-settings"));
	window.click("#toolbar #nudge-show-buttons");
	REQUIRE(window.app.waitUntil([&] { return visible("#toolbar button[nudge=edit.nudgeRight]"); }));
	CHECK(hasClass(window.app, "#toolbar #nudge-show-buttons", "checked"));
	window.click("#toolbar #nudge-show-buttons");
	REQUIRE(window.app.waitUntil([&] { return !visible("#toolbar button[nudge=edit.nudgeRight]"); }));
	window.click("#toolbar #nudge-show-buttons");
	REQUIRE(window.app.waitUntil([&] { return visible("#toolbar button[nudge=edit.nudgeRight]"); }));

	// The snap grid is a bar, and the nudge grid is linked to it: the menu checks Link to Grid, no format, and has
	// that grid's steps.
	window.call("snap.set", {{"on", true}, {"grid", "bar"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.snap().grid() == engine::GridType::Bar; }));
	window.click("#toolbar #nudge-settings");
	REQUIRE(window.app.waitUntil([&] { return visible("#nudge-settings-menu"); }));
	CHECK(hasClass(window.app, "#nudge-settings-menu > menuitem[nudge-link=grid]", "checked"));
	CHECK(!hasClass(window.app, "#nudge-settings-menu > menuitem[nudge-link=primaryTimeFormat]", "checked"));
	CHECK(!hasClass(window.app, "#nudge-settings-menu > menuitem[nudge-format=barsBeats]", "checked"));
	CHECK(steps() == 3); // bar, beat and quantize, not adapt to zoom, which the view chooses
	CHECK(hasClass(window.app, "#nudge-settings-menu > menuitem[nudge-grid=bar]", "checked"));

	// A time format of its own deactivates both links (p. 258); its step is the nudges' then, a beat here.
	window.click("#nudge-settings-menu > menuitem[nudge-format=barsBeats]");
	REQUIRE(window.app.waitUntil([&] { return nudge().at("format") == "barsBeats"; }));
	REQUIRE(window.app.waitUntil(
		[&] { return nudge().at("linkToGrid") == false && nudge().at("linkToPrimaryTimeFormat") == false; }));
	REQUIRE(window.app.waitUntil([&] { return window.display.nudge().source == engine::NudgeGridSource::Own; }));
	window.click("#toolbar #nudge-settings");
	REQUIRE(window.app.waitUntil([&] { return visible("#nudge-settings-menu"); }));
	CHECK(hasClass(window.app, "#nudge-settings-menu > menuitem[nudge-format=barsBeats]", "checked"));
	CHECK(!hasClass(window.app, "#nudge-settings-menu > menuitem[nudge-link=grid]", "checked"));
	window.click("#nudge-settings-menu > menuitem[nudge-grid=beat]");
	REQUIRE(window.app.waitUntil([&] { return nudge().at("grids").at("barsBeats") == "beat"; }));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.display.nudge().grids.at(static_cast<size_t>(engine::GridFormat::BarsBeats)) ==
				engine::GridType::Beat;
		}));
	window.display.select({part});
	window.click("#toolbar button[nudge=edit.nudgeRight]");
	REQUIRE(window.app.waitUntil([&] { return window.part(part).at("position") == 5 * g_quarter; }));

	// Seconds keep a step of their own: a second moves the part two quarters at 120 BPM.
	window.click("#toolbar #nudge-settings");
	REQUIRE(window.app.waitUntil([&] { return visible("#nudge-settings-menu"); }));
	window.click("#nudge-settings-menu > menuitem[nudge-format=seconds]");
	REQUIRE(window.app.waitUntil([&] { return nudge().at("format") == "seconds"; }));
	REQUIRE(window.app.waitUntil([&] { return steps() == 4; })); // 1ms, 10ms, 100ms and 1000ms
	window.click("#toolbar #nudge-settings");
	REQUIRE(window.app.waitUntil([&] { return visible("#nudge-settings-menu"); }));
	window.click("#nudge-settings-menu > menuitem[nudge-grid=1000ms]");
	REQUIRE(window.app.waitUntil([&] { return nudge().at("grids").at("seconds") == "1000ms"; }));
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.display.nudge().grids.at(static_cast<size_t>(engine::GridFormat::Seconds)) ==
				engine::GridType::Ms1000;
		}));
	window.click("#toolbar button[nudge=edit.nudgeRight]");
	REQUIRE(window.app.waitUntil([&] { return window.part(part).at("position") == 7 * g_quarter; }));

	// Link to Primary Time Format follows the project's time format, bars and beats, at the step width that it keeps
	// there: the beat chosen above. Clicking the link that is on turns both off again.
	window.click("#toolbar #nudge-settings");
	REQUIRE(window.app.waitUntil([&] { return visible("#nudge-settings-menu"); }));
	window.click("#nudge-settings-menu > menuitem[nudge-link=primaryTimeFormat]");
	REQUIRE(window.app.waitUntil([&] { return nudge().at("linkToPrimaryTimeFormat") == true; }));
	REQUIRE(window.app.waitUntil(
		[&] { return window.display.nudge().source == engine::NudgeGridSource::PrimaryTimeFormat; }));
	window.click("#toolbar button[nudge=edit.nudgeRight]");
	REQUIRE(window.app.waitUntil([&] { return window.part(part).at("position") == 8 * g_quarter; }));
	window.click("#toolbar #nudge-settings");
	REQUIRE(window.app.waitUntil([&] { return visible("#nudge-settings-menu"); }));
	CHECK(hasClass(window.app, "#nudge-settings-menu > menuitem[nudge-link=primaryTimeFormat]", "checked"));
	window.click("#nudge-settings-menu > menuitem[nudge-link=primaryTimeFormat]");
	REQUIRE(window.app.waitUntil([&] { return nudge().at("linkToPrimaryTimeFormat") == false; }));
	REQUIRE(window.app.waitUntil([&] { return nudge().at("linkToGrid") == false; }));

	// Under a link, a step belongs to the format the nudge grid follows and leaves the own format as it is: linked to
	// the primary time format, bars and beats, a bar keeps seconds as the own format.
	window.click("#toolbar #nudge-settings");
	REQUIRE(window.app.waitUntil([&] { return visible("#nudge-settings-menu"); }));
	window.click("#nudge-settings-menu > menuitem[nudge-link=primaryTimeFormat]");
	REQUIRE(window.app.waitUntil([&] { return nudge().at("linkToPrimaryTimeFormat") == true; }));
	window.click("#toolbar #nudge-settings");
	REQUIRE(window.app.waitUntil([&] { return visible("#nudge-settings-menu"); }));
	window.click("#nudge-settings-menu > menuitem[nudge-grid=bar]");
	REQUIRE(window.app.waitUntil([&] { return nudge().at("grids").at("barsBeats") == "bar"; }));
	CHECK(nudge().at("format") == "seconds");
	CHECK(nudge().at("linkToPrimaryTimeFormat") == true);

	// Under Link to Grid the nudges take the snap grid's step (p. 62), so the menu changes the snap grid, as the grid
	// type menu does, and the nudge grid stays linked to it.
	window.click("#toolbar #nudge-settings");
	REQUIRE(window.app.waitUntil([&] { return visible("#nudge-settings-menu"); }));
	window.click("#nudge-settings-menu > menuitem[nudge-link=grid]");
	REQUIRE(window.app.waitUntil([&] { return nudge().at("linkToGrid") == true; }));
	window.click("#toolbar #nudge-settings");
	REQUIRE(window.app.waitUntil([&] { return visible("#nudge-settings-menu"); }));
	window.click("#nudge-settings-menu > menuitem[nudge-grid=beat]");
	REQUIRE(window.app.waitUntil([&] { return window.call("snap.get").at("grid") == "beat"; }));
	CHECK(nudge().at("linkToGrid") == true);
	CHECK(nudge().at("format") == "seconds");
}

namespace
{
	// The toolbar's sections in their order, without those hidden in the setup pane, such as the Nudge section by
	// default.
	std::vector<std::string> shownSections(Window& window)
	{
		std::vector<std::string> shown;
		for (const std::string& name : window.app.appUi().docking().sections("project", "toolbar"))
			if (!hasClass(window.app, "#toolbar [section=" + name + "]", "hidden"))
				shown.push_back(name);
		return shown;
	}

	// Checks what the room in the project window's toolbar shows of an order of its sections (#1178, #1188): the
	// shown sections before the spacer come first, those the window has no room for (.no-room) after them, and the
	// first of those would not fit where the spacer is; no button covers the next one, the gaps are those of the
	// order `expected` measured, and the last section ends as far from the toolbar's right edge as the first button
	// starts from its left one. Returns the sections shown. Steps the shell first, unless step is false.
	std::vector<std::string> checkToolbarRoom(
		Window& window, const std::vector<std::string>& sections, const ToolbarGaps& expected, bool step = true)
	{
		if (step)
			window.app.shell().step(std::chrono::milliseconds(0));
		// The sections hidden in the setup pane, such as the Nudge section by default, take no room.
		std::vector<std::string> order;
		for (const std::string& name : sections)
			if (!hasClass(window.app, "#toolbar [section=" + name + "]", "hidden"))
				order.push_back(name);
		const ToolbarGaps gaps = toolbarGaps(window, order, false);
		const double ratio = window.app.main().dpRatio();
		if (gaps.between.empty())
			CHECK(std::abs(gaps.inset - expected.inset) <= 1.0); // no gap between sections before the last place
		else
			checkToolbarGaps(gaps, expected, ratio);
		CHECK(gaps.tightest >= 0.0);
		CHECK(gaps.spacer >= 0.0);
		std::vector<std::string> shown;
		bool roomLeft = true;
		const bool warpGone = hasClass(window.app, "#toolbar-quantize-warp", "no-room");
		for (size_t i = 0; i + 1 < order.size(); ++i)
		{
			INFO("section " << order[i]);
			const Json section = element(window.app, "#toolbar [section=" + order[i] + "]");
			const bool noRoom = hasClass(window.app, "#toolbar [section=" + order[i] + "]", "no-room");
			CHECK(section.at("visible").get<bool>() == !noRoom);
			if (noRoom && roomLeft)
			{
				// With its 3 dp gap it needs more than the spacer's width.
				CHECK(section.at("box").at("width").get<double>() + (3.0 * ratio) > gaps.spacer);
				CHECK(section.at("box").at("width").get<double>() > 0.0); // laid out, where it can't be seen
			}
			CHECK((noRoom || roomLeft)); // the last before the spacer go first
			roomLeft = roomLeft && !noRoom;
			if (!noRoom)
				shown.push_back(order[i]);
		}
		CHECK(!hasClass(window.app, "#toolbar [section=" + order.back() + "]", "no-room")); // after the spacer
		shown.push_back(order.back());
		// Warp Quantize On/Off goes before any section, and only while the shown sections fit without it (#1234).
		if (warpGone)
		{
			CHECK(!element(window.app, "#toolbar-quantize-warp").at("visible").get<bool>());
			if (shown.size() == order.size()) // with its 2 dp margin it needs more than the spacer's width
				CHECK(
					element(window.app, "#toolbar-quantize-warp").at("box").at("width").get<double>() + (2.0 * ratio) >
					gaps.spacer);
		}
		else if (order.back() != "quantize" && std::find(shown.begin(), shown.end(), "quantize") != shown.end())
		{
			CHECK(shown.size() == order.size());
		}
		// The shown sections fit inside the toolbar. x and width are rounded separately at fractional dp ratios, so
		// the inset may differ by up to 2 px.
		const Json bar = element(window.app, "#toolbar").at("box");
		const Json last = element(window.app, "#toolbar [section=" + order.back() + "]").at("box");
		const double rightInset = bar.at("x").get<double>() + bar.at("width").get<double>() -
			last.at("x").get<double>() - last.at("width").get<double>();
		CHECK(std::abs(rightInset - gaps.inset) <= 2.0);
		return shown;
	}
}

namespace
{
	// The shell fits windows into their monitor, 1024 pixels wide on CI: smaller dp ratios give the wider dp widths,
	// 0.7 about 1463 dp, 0.8 1280 dp and 0.9316 about 1099.2 dp, between the widths of whole dp (#1178).
	void toolbarRoomAtWidth(int width)
	{
		INFO("window width " << width);
		Window window(width);
		REQUIRE(window.app.main().pixelSize().width == width); // a smaller display would test something else
		ui::Docking& docking = window.app.appUi().docking();
		const std::vector<std::string> defaults = shownSections(window);
		// Narrower in dp first, then wider: the sections the room hid show again.
		std::vector<float> ratios = {1.25F, 1.0F};
		if (width == 1024)
			ratios.insert(ratios.end(), {0.9316F, 0.8F, 0.7F});
		for (const float ratio : ratios)
		{
			const double dp = width / static_cast<double>(ratio);
			INFO("dp ratio " << ratio << ", " << dp << " dp");
			window.app.setDpRatio(ratio);
			docking.resetSections("project", "toolbar");
			const ToolbarGaps reference = toolbarGaps(window, defaults);
			const std::vector<std::string> shown = checkToolbarRoom(window, defaults, reference);
			if (dp >= 1400.0)
				CHECK(shown == defaults);
			if (dp <= 840.0)
				CHECK(shown.size() < defaults.size());

			// Quantize first: its controls have no gap of their own before them.
			docking.moveSection("project", "toolbar", "quantize", defaults.front());
			checkToolbarRoom(window, docking.sections("project", "toolbar"), reference);

			// The sections that go first in the default order, in places in the middle.
			docking.moveSection("project", "toolbar", "rootKey", "tools");
			docking.moveSection("project", "toolbar", "trackVisibility", "autoScroll");
			const std::vector<std::string> inside = docking.sections("project", "toolbar");
			// After Constrain Delay Compensation, hidden by default, and quantize.
			REQUIRE(inside.at(2) == "rootKey");
			checkToolbarRoom(window, inside, reference);
		}
	}
}

// One test per window width, as each starts the app and runs the dp ratios: together they took a sanitizer build
// almost three minutes.
TEST_CASE("the toolbar shows the sections it has room for, the last before the spacer going first, in a 1024 pixel "
		  "wide window",
	"[ui]")
{
	toolbarRoomAtWidth(1024);
}

TEST_CASE("the toolbar shows the sections it has room for, the last before the spacer going first, in a 900 pixel "
		  "wide window",
	"[ui]")
{
	toolbarRoomAtWidth(900);
}

TEST_CASE("the toolbar shows the sections it has room for, the last before the spacer going first, in a 840 pixel "
		  "wide window",
	"[ui]")
{
	toolbarRoomAtWidth(840);
}

TEST_CASE("the toolbar shows the sections it has room for, the last before the spacer going first, in a 800 pixel "
		  "wide window",
	"[ui]")
{
	toolbarRoomAtWidth(800);
}

TEST_CASE("the toolbar shows the sections it has room for, the last before the spacer going first, in a 700 pixel "
		  "wide window",
	"[ui]")
{
	toolbarRoomAtWidth(700);
}

TEST_CASE("Warp Quantize On/Off goes from the toolbar before any section does", "[ui]")
{
	// The reference's toolbar hides its items one after another as the window narrows (the reference manual, p. 65).
	Window window(1024);
	const std::vector<std::string> defaults = shownSections(window);
	const auto noRoom = [&window](const std::string& selector) { return hasClass(window.app, selector, "no-room"); };
	const std::string warp = "#toolbar-quantize-warp";
	// Narrower in dp step by step, from about 1463 dp, until the quantize section goes, and on until the section
	// before it goes too: the steps, about 10 to 20 dp, are narrower than the toggle, so they pass through the room the
	// toggle frees, which only the quantize section may take (#1382).
	const auto quantize = std::find(defaults.begin(), defaults.end(), "quantize");
	REQUIRE(quantize != defaults.end());
	REQUIRE(quantize != defaults.begin());
	const std::string before = "#toolbar [section=" + *(quantize - 1) + "]";
	bool warpGone = false;
	bool quantizeGone = false;
	bool alone = false; // gone while every section showed
	for (int step = 0; !noRoom(before); ++step)
	{
		const float ratio = 0.7F + (0.01F * static_cast<float>(step));
		REQUIRE(ratio < 2.0F);
		INFO("dp ratio " << ratio);
		window.app.setDpRatio(ratio);
		window.app.shell().step(std::chrono::milliseconds(0));
		if (noRoom("#toolbar [section=quantize]"))
		{
			CHECK(!noRoom(warp)); // the section's parts show with it again
			quantizeGone = true;
		}
		else
		{
			CHECK(!quantizeGone); // once gone, it stays gone in narrower windows
			if (warpGone)
				CHECK(noRoom(warp)); // so does the toggle while the section shows
			warpGone = noRoom(warp);
		}
		const ToolbarGaps reference = toolbarGaps(window, defaults, false); // the gaps at this dp ratio
		const std::vector<std::string> shown = checkToolbarRoom(window, defaults, reference, false);
		alone = alone || (warpGone && shown.size() == defaults.size());
	}
	CHECK(quantizeGone);
	CHECK(alone);

	// Wider again: the section and its toggle show.
	window.app.setDpRatio(0.7F);
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(element(window.app, warp).at("visible").get<bool>());
	CHECK(!noRoom(warp));
}

TEST_CASE("the toolbar makes room for its sections with the widest labels, and for those the user hides", "[ui]")
{
	for (const int width : {1000, 840})
	{
		INFO("window width " << width);
		Window window(width);
		REQUIRE(window.app.main().pixelSize().width == width);
		ui::Docking& docking = window.app.appUi().docking();
		const std::vector<std::string> defaults = shownSections(window);
		const ToolbarGaps reference = toolbarGaps(window, defaults);
		const std::vector<std::string> before = checkToolbarRoom(window, defaults, reference);

		// The snap type's and the grid type's longest names make their buttons wider (#1188).
		window.call("snap.set", {{"type", "eventsGridCursor"}, {"grid", "adaptToZoom"}});
		REQUIRE(window.app.waitUntil(
			[&] { return element(window.app, "#grid-type").value("text", "") == "Adapt to Zoom"; }));
		// Fitted in the step that shows the new labels, before the shell drew them.
		const std::vector<std::string> wide = checkToolbarRoom(window, defaults, reference, false);
		CHECK(wide.size() < before.size());

		// The sections the user hides in the setup pane make room for the next one, which comes after them: the tools,
		// the widest, make room for any one section, such as the Quantize section at 1000 pixels.
		REQUIRE(wide.size() >= 4);
		const std::string& next = defaults.at(wide.size() - 1); // the first one without room
		docking.setSectionHidden("project", "toolbar", "zoomPresets", true);
		docking.setSectionHidden("project", "toolbar", "tools", true);
		std::vector<std::string> order;
		for (const std::string& name : defaults)
			if (name != "zoomPresets" && name != "tools")
				order.push_back(name);
		const std::vector<std::string> roomMade = checkToolbarRoom(window, order, reference);
		CHECK(std::find(roomMade.begin(), roomMade.end(), next) != roomMade.end());
		CHECK(!hasClass(window.app, "#toolbar [section=zoomPresets]", "no-room"));
	}
}

TEST_CASE("an edit in the inspector goes to the track it started on when another track shows", "[ui]")
{
	Window window;
	const uint64_t vox = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	const uint64_t bass = window.addTrack({{"type", "audio"}, {"name", "Bass"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 2; }));
	window.list.select({vox});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));

	// Notes typed for one track, then another track selected: the notes are the first one's, not the other's.
	window.click(".inspector textarea.notepad");
	window.app.ui().text(std::nullopt, "Double the chorus");
	window.list.select({bass});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Bass"));
	REQUIRE(window.app.waitUntil([&] { return window.channel(vox).value("notes", "") == "Double the chorus"; }));
	window.click(".inspector textarea.notepad");
	window.app.ui().key(std::nullopt, "Escape");
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.channel(bass).value("notes", "").empty());

	// The same for a name being typed.
	window.click(".inspector textdisplay.inspector-name", ui::MouseButton::Left, 2);
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().text(std::nullopt, "Low End");
	window.list.select({vox});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	REQUIRE(window.app.waitUntil([&] { return window.find("tracks", bass).at("name") == "Low End"; }));
	CHECK(window.find("tracks", vox).at("name") == "Vox");
}

TEST_CASE("a drag, wheel turns or a held arrow key on a volume or pan field is one undo step, up to the project's "
		  "maximum, and a typed value one of its own",
	"[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}, {"timeBase", "linear"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 1; }));
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	window.call("project.set", {{"maxVolume", 12.0}});
	REQUIRE(window.app.waitUntil(
		[&] { return attribute(window.app, ".inspector valuefield[control=volume]", "max") == "12"; }));

	// A drag up to the name, far past the maximum: one step, which goes back to 0 dB.
	int64_t position = window.historyPosition();
	window.app.ui().drag(std::nullopt, {".inspector valuefield[control=volume]", 0, std::nullopt},
		{".inspector textdisplay.inspector-name", 0, std::nullopt});
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("volume") == 12.0; }));
	CHECK(window.historyPosition() == position + 1);
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("volume") == 0.0; }));

	// Wheel turns on the pan, until the mouse leaves: one step.
	position = window.historyPosition();
	for (int turn = 0; turn < 3; ++turn)
		window.app.ui().wheel(std::nullopt, {".inspector valuefield[control=pan]", 0, std::nullopt}, 0.0F, -1.0F);
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("pan") == 0.03; }));
	CHECK(window.historyPosition() == position + 1);
	window.app.ui().move(std::nullopt, {".inspector [row=pan] .inspector-label", 0, std::nullopt});
	window.app.ui().wheel(std::nullopt, {".inspector valuefield[control=pan]", 0, std::nullopt}, 0.0F, -1.0F);
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("pan") == 0.04; }));
	CHECK(window.historyPosition() == position + 2);

	// Up held on the focused volume, its key down repeating until it is released: one step. A typed value is one of
	// its own.
	window.click(".inspector valuefield[control=volume]");
	position = window.historyPosition();
	for (int repeat = 0; repeat < 3; ++repeat)
		window.app.ui().key(std::nullopt, "Up", ui::KeyAction::Down);
	window.app.ui().key(std::nullopt, "Up", ui::KeyAction::Up);
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("volume") == 1.5; }));
	CHECK(window.historyPosition() == position + 1);
	window.type(".inspector valuefield[control=volume]", "-6");
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("volume") == -6.0; }));
	CHECK(window.historyPosition() == position + 2);
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("volume") == 1.5; }));
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("volume") == 0.0; }));

	// The info line's volume of an audio event, dragged down.
	const Json media =
		window.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = window.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const uint64_t event =
		window
			.call("audioEvent.add", {{"track", audio}, {"clip", clip.at("id")}, {"position", 96000}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("audioEvents").size() == 1; }));
	window.display.select({event});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "take"));
	position = window.historyPosition();
	window.app.ui().drag(std::nullopt, {"#info-line valuefield[field=volume]", 0, std::nullopt},
		{".inspector [section=notepad]", 0, std::nullopt});
	REQUIRE(window.app.waitUntil([&] { return window.find("audioEvents", event).at("volume") < -1.0; }));
	CHECK(window.historyPosition() == position + 1);
	window.call("history.undo");
	CHECK(window.app.waitUntil([&] { return window.find("audioEvents", event).at("volume") == 0.0; }));
}

TEST_CASE("the inspector's Read and Write Automation switch the track's, and show a write pass", "[ui]")
{
	Window window;
	auto& app = window.app;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	const uint64_t folder = window.addTrack({{"type", "folder"}, {"name", "Folder"}});
	REQUIRE(app.waitUntil([&] { return window.display.project().at("tracks").size() == 2; }));
	const std::string read = ".inspector [section=basics] button[control=read]";
	const std::string write = ".inspector [section=basics] button[control=write]";
	// A track without a channel has neither.
	window.list.select({folder});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Folder"));
	CHECK(element(app, read).at("visible") == false);
	CHECK(element(app, write).at("visible") == false);
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));

	// Read has nothing to read until the track has automation.
	CHECK(element(app, read).at("attributes").contains("disabled"));
	for (const char* target : {"volume", "pan"})
		window.call("automationLane.add", {{"track", audio}, {"target", {{"type", target}}}});
	const auto reads = [&]
	{
		std::vector<bool> lanes;
		const Json listed = window.call("automationLane.list", {{"track", audio}}).at("lanes");
		for (const Json& lane : listed)
			lanes.push_back(lane.at("read").get<bool>());
		return lanes;
	};
	const auto lit = [&](const std::string& button, const char* state, bool on)
	{ return app.waitUntil([&] { return hasClass(app, button, state) == on; }); };
	REQUIRE(lit(read, "checked", true));
	int64_t position = window.historyPosition();
	window.click(read);
	REQUIRE(app.waitUntil([&] { return reads() == std::vector<bool>{false, false}; }));
	CHECK(lit(read, "checked", false));
	CHECK(window.historyPosition() == position + 1);
	window.click(read);
	REQUIRE(app.waitUntil([&] { return reads() == std::vector<bool>{true, true}; }));
	CHECK(lit(read, "checked", true));
	// Another client's change shows: one lane that doesn't read turns it off.
	const Json lane = window.call("automationLane.list", {{"track", audio}}).at("lanes")[0].at("id");
	window.call("automationLane.set", {{"lane", lane}, {"read", false}});
	CHECK(lit(read, "checked", false));

	position = window.historyPosition();
	window.click(write);
	REQUIRE(app.waitUntil([&] { return window.find("tracks", audio).at("writeAutomation") == true; }));
	CHECK(lit(write, "checked", true));
	CHECK(window.historyPosition() == position + 1);
	window.click(write);
	REQUIRE(app.waitUntil([&] { return window.find("tracks", audio).at("writeAutomation") == false; }));
	CHECK(lit(write, "checked", false));
	window.call("track.set", {{"track", audio}, {"writeAutomation", true}});
	REQUIRE(lit(write, "checked", true));

	// A pass lights it as writing, and a click then punches out and leaves the track write-enabled (pp. 872, 885).
	window.call("transport.play");
	window.call("channel.set", {{"channel", window.channel(audio).at("id")}, {"volume", -6.0}});
	REQUIRE(lit(write, "writing", true));
	CHECK(!hasClass(app, write, "writing-plugin"));
	window.click(write);
	REQUIRE(lit(write, "writing", false));
	CHECK(hasClass(app, write, "checked"));
	CHECK(window.find("tracks", audio).at("writeAutomation") == true);
}

TEST_CASE("the inspector's Volume and Pan on a MIDI track are its MIDI volume and pan", "[ui]")
{
	Window window;
	auto& app = window.app;
	const uint64_t midi = window.addTrack({{"type", "midi"}, {"name", "Keys"}});
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	REQUIRE(app.waitUntil([&] { return window.display.project().at("tracks").size() == 2; }));
	const auto unavailable = [&](const char* row)
	{ return hasClass(app, std::string(".inspector [row=") + row + "]", "unavailable"); };
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	CHECK(unavailable("midiVolume"));
	CHECK(unavailable("midiPan"));
	window.list.select({midi});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	CHECK(unavailable("volume"));
	CHECK(unavailable("pan"));
	CHECK(!unavailable("midiVolume"));
	CHECK(!unavailable("midiPan"));
	const std::string volume = ".inspector valuefield[control=midiVolume]";
	const std::string pan = ".inspector valuefield[control=midiPan]";

	// Wheel turns until the mouse leaves are one step, a typed value is one of its own.
	const Json before = window.channel(midi);
	int64_t position = window.historyPosition();
	for (int turn = 0; turn < 3; ++turn)
		app.ui().wheel(std::nullopt, {volume, 0, std::nullopt}, 0.0F, 1.0F);
	REQUIRE(app.waitUntil([&] { return window.channel(midi).at("midiVolume") == 124; }));
	CHECK(window.historyPosition() == position + 1);
	window.type(pan, "32");
	REQUIRE(app.waitUntil([&] { return window.channel(midi).at("midiPan") == 32; }));
	CHECK(window.historyPosition() == position + 2);
	window.call("history.undo");
	window.call("history.undo");
	REQUIRE(app.waitUntil([&] { return window.channel(midi) == before; }));
	CHECK(window.shows(volume, "127"));
	CHECK(window.shows(pan, "64"));
	// A drag, and a held arrow key.
	position = window.historyPosition();
	app.ui().drag(std::nullopt, {volume, 0, std::nullopt}, {".inspector [row=bank]", 0, std::nullopt});
	REQUIRE(app.waitUntil([&] { return window.channel(midi).at("midiVolume") < 127; }));
	CHECK(window.historyPosition() == position + 1);
	window.click(pan);
	for (int repeat = 0; repeat < 3; ++repeat)
		app.ui().key(std::nullopt, "Up", ui::KeyAction::Down);
	app.ui().key(std::nullopt, "Up", ui::KeyAction::Up);
	REQUIRE(app.waitUntil([&] { return window.channel(midi).at("midiPan") == 67; }));
	CHECK(window.historyPosition() == position + 2);
	// Another client's change.
	window.call("channel.set", {{"channel", window.channel(midi).at("id")}, {"midiVolume", 100}, {"midiPan", 10}});
	CHECK(window.shows(volume, "100"));
	CHECK(window.shows(pan, "10"));
}

TEST_CASE(
	"the inspector and the track list choose an instrument track's instrument and program and open its panel", "[ui]")
{
	Window window;
	auto& app = window.app;
	window.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	Json controls = window.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	CHECK(controls.at("instrument").dump().find("\"editInstrument\"") != std::string::npos); // by default
	controls["instrument"] = {"editInstrument", "instrument", "program"};
	window.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	const uint64_t synth = window.addTrack({{"type", "instrument"}, {"name", "Synth"}, {"timeBase", "linear"}});
	const uint64_t midi = window.addTrack({{"type", "midi"}, {"name", "Keys"}});
	REQUIRE(app.waitUntil([&] { return window.display.project().at("tracks").size() == 2; }));
	const uint64_t channel = window.channel(synth).at("id").get<uint64_t>();
	const std::string row = "#track-list listitem[value=\"" + std::to_string(synth) + "\"] ";
	const std::string instrument = ".inspector select[control=instrument]";
	const std::string program = ".inspector select[control=program]";
	const std::string edit = ".inspector .inspector-edit-instrument";
	const auto disabled = [&](const std::string& selector)
	{ return element(app, selector).at("attributes").contains("disabled"); };
	const auto selected = [&](const std::string& selector, const std::string& value)
	{ return app.waitUntil([&] { return element(app, selector).at("value") == value; }); };

	// Only an instrument track has them.
	window.list.select({midi});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	CHECK(hasClass(app, ".inspector [row=instrument]", "unavailable"));
	window.list.select({synth});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Synth"));
	CHECK(!hasClass(app, ".inspector [row=instrument]", "unavailable"));
	CHECK(disabled(edit)); // no instrument yet
	CHECK(disabled(row + "button[control=editInstrument]"));

	// The list offers what the add track dialog does: No Instrument and the instruments of the active collection.
	std::vector<std::string> offered{""};
	const Json processors = window.call("processor.list").at("processors");
	for (const Json& processor : processors)
		if (processor.at("instrument") == true && processor.at("offered") == true)
			offered.push_back(processor.at("id").get<std::string>());
	std::sort(offered.begin(), offered.end());
	for (const std::string& list : {instrument, row + "select[control=instrument]"})
	{
		CAPTURE(list);
		REQUIRE(app.waitUntil([&] { return test::selectOptions(app, list).size() == offered.size(); }));
		std::vector<std::string> values;
		const Json options = test::selectOptions(app, list);
		for (const Json& option : options)
			values.push_back(option.at("value").get<std::string>());
		std::sort(values.begin(), values.end());
		CHECK(values == offered);
	}

	// Choosing one is one undo step, and both places show it.
	const int64_t position = window.historyPosition();
	window.choose(instrument, "testSynth");
	REQUIRE(app.waitUntil([&] { return window.channel(synth).at("instrument") == "testSynth"; }));
	CHECK(window.historyPosition() == position + 1);
	CHECK(selected(row + "select[control=instrument]", "testSynth"));
	CHECK(app.waitUntil([&] { return !disabled(edit) && !disabled(row + "button[control=editInstrument]"); }));
	window.call("history.undo");
	REQUIRE(app.waitUntil([&] { return window.channel(synth).at("instrument").get<std::string>().empty(); }));
	CHECK(selected(instrument, ""));
	CHECK(selected(row + "select[control=instrument]", ""));
	window.choose(row + "select[control=instrument]", "testSynth");
	REQUIRE(app.waitUntil([&] { return window.channel(synth).at("instrument") == "testSynth"; }));
	CHECK(selected(instrument, "testSynth"));

	// Programs, from the inspector and from another client.
	window.choose(program, "Pad");
	REQUIRE(selected(row + "select[control=program]", "Pad"));
	CHECK(selected(program, "Pad"));
	CHECK(window.historyPosition() == position + 2);
	window.call("instrument.loadProgram", {{"channel", channel}, {"program", "Pluck"}});
	CHECK(selected(program, "Pluck"));
	CHECK(selected(row + "select[control=program]", "Pluck"));

	// Edit Instrument opens the instrument's panel, from both.
	const auto panel = [&]() -> std::optional<ui::WindowId>
	{
		for (const ui::Window* each : app.shell().windows())
			if (const Json found = app.ui().dom(each->id(), "#instrument-panel", 0).at("elements");
				!found.empty() && found[0].at("attributes").at("channel") == std::to_string(channel))
				return each->id();
		return std::nullopt;
	};
	for (const std::string& button : {edit, row + "button[control=editInstrument]"})
	{
		CAPTURE(button);
		window.click(button);
		REQUIRE(app.waitUntil([&] { return panel().has_value(); }));
		app.ui().close(panel().value_or(0), false);
		REQUIRE(app.waitUntil([&] { return !panel(); }));
	}

	// An instrument the list doesn't offer still shows while a track plays it.
	window.call("channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
	CHECK(selected(instrument, "noteProbe"));
	window.call("channel.set", {{"channel", channel}, {"instrument", "testSynth"}});
	REQUIRE(selected(instrument, "testSynth"));

	// A frozen track offers no change.
	const uint64_t part = window.addPart(synth, 0, 4800, "Part");
	window.call("note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", 4800}, {"pitch", 60}, {"velocity", 0.8}}}}});
	window.call("track.freeze", {{"tracks", {synth}}});
	REQUIRE(
		app.waitUntil([&] { return !window.find("tracks", synth).at("frozen").is_null(); }, std::chrono::seconds(60)));
	for (const std::string& list :
		{instrument, program, row + "select[control=instrument]", row + "select[control=program]"})
	{
		CAPTURE(list);
		CHECK(app.waitUntil([&] { return disabled(list); }));
	}
	CHECK(!disabled(edit)); // its panel still opens, as from the rack
	window.list.select({midi});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	CHECK(!disabled(program));
}

TEST_CASE("the inspector and the track list offer the external instruments that are set up", "[ui]")
{
	Window window;
	auto& app = window.app;
	// The track list's row shows the instrument list only when the user's track controls say so.
	Json controls = window.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	controls["instrument"] = {"editInstrument", "instrument", "program"};
	window.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	const uint64_t synth = window.addTrack({{"type", "instrument"}, {"name", "Synth"}});
	REQUIRE(app.waitUntil([&] { return window.display.project().at("tracks").size() == 1; }));
	window.list.select({synth});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Synth"));
	const std::string instrument = ".inspector select[control=instrument]";
	const std::string list = "#track-list listitem[value=\"" + std::to_string(synth) + "\"] select[control=instrument]";
	const auto option = [&](const std::string& selector, const std::string& value) -> std::optional<Json>
	{
		for (const Json& each : test::selectOptions(app, selector))
			if (each.at("value") == value)
				return each;
		return std::nullopt;
	};
	const auto selected = [&](const std::string& selector, const std::string& value)
	{ return app.waitUntil([&] { return element(app, selector).at("value") == value; }); };

	// Neither list offers one before it is set up.
	for (const std::string& selector : {instrument, list})
	{
		CAPTURE(selector);
		REQUIRE(app.waitUntil([&] { return test::selectOptions(app, selector).size() > 1; }));
		CHECK(!option(selector, "externalInstrument:Brass").has_value());
	}

	// One that is set up joins both, tagged External (reference manual p. 49).
	window.call("externalInstrument.add", {{"name", "Brass"}});
	for (const std::string& selector : {instrument, list})
	{
		CAPTURE(selector);
		REQUIRE(app.waitUntil([&] { return option(selector, "externalInstrument:Brass").has_value(); }));
		const Json chosen = option(selector, "externalInstrument:Brass").value_or(Json::object());
		const std::string text = chosen.value("text", std::string());
		CHECK(text.find("Brass") != std::string::npos);
		CHECK(text.find("External") != std::string::npos);
	}

	// Choosing it in the inspector makes the track play it, and both lists show it.
	const int64_t position = window.historyPosition();
	window.choose(instrument, "externalInstrument:Brass");
	REQUIRE(app.waitUntil([&] { return window.channel(synth).at("instrument") == "externalInstrument:Brass"; }));
	CHECK(selected(instrument, "externalInstrument:Brass"));
	CHECK(selected(list, "externalInstrument:Brass"));
	CHECK(window.historyPosition() == position + 1);

	// While it isn't set up any more, a track that plays it still says which instrument it is, without the prefix.
	window.call("externalInstrument.remove", {{"name", "Brass"}});
	for (const std::string& selector : {instrument, list})
	{
		CAPTURE(selector);
		REQUIRE(app.waitUntil(
			[&]
			{
				const auto found = option(selector, "externalInstrument:Brass");
				return found.has_value() && found->at("text") == "Brass";
			}));
		CHECK(selected(selector, "externalInstrument:Brass"));
	}
}

TEST_CASE("the inspector's channel choices stay while an older project read answers", "[ui]")
{
	test::CommandHolds holds;
	Window window;
	const test::ReleaseHolds releaseHolds{holds};
	window.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(window.app.engine(), "holder");
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Audio"}});
	const uint64_t midi = window.addTrack({{"type", "midi"}, {"name", "MIDI"}});
	const uint64_t other = window.addTrack({{"type", "midi"}, {"name", "Other"}});
	const uint64_t group = window.addTrack({{"type", "group"}});
	const Json groupChannel = window.channel(group).at("id");
	window.call("settings.set",
		{{"key", "midi.devices"},
			{"value",
				{{"Keys",
					{{"banks",
						{{{"name", "Patches"}, {"patches", {{{"name", "Piano"}, {"program", 2}, {"bank", 7}}}}}}}}}}}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 4; }));
	ui::EngineBinding& binding = window.app.appUi().binding();
	struct Choice
	{
		uint64_t track;
		std::string control;
		std::string key;
		Json before;
		Json after;
		std::string shown;
		bool all;
		std::string device;
	};
	const std::vector<Choice> choices = {{audio, "input", "input", 0, groupChannel, groupChannel.dump(), false, ""},
		{audio, "output", "output", 0, groupChannel, groupChannel.dump(), false, ""},
		{midi, "input", "midiInput", "all", "chordPads", "chordPads", false, ""},
		{midi, "midiChannel", "midiChannel", nullptr, 2, "2", false, ""},
		{midi, "midiChannel", "midiChannel", 2, nullptr, "any", false, ""},
		{midi, "device", "device", "", "Keys", "Keys", false, ""}, {midi, "bank", "bank", nullptr, 3, "4", false, ""},
		{midi, "bank", "bank", 3, nullptr, "Off", false, ""}, {midi, "program", "program", nullptr, 2, "2:", false, ""},
		{midi, "program", "program", 2, nullptr, "off", false, ""},
		{midi, "program", "program", nullptr, 2, "2:7", false, "Keys"},
		{audio, "mute", "mute", false, true, "", false, ""},
		{audio, "record", "recordEnable", false, true, "", false, ""},
		{audio, "monitor", "monitor", false, true, "", false, ""},
		{midi, "input", "midiInput", "all", "chordPads", "chordPads", true, ""}};
	size_t held = 0;
	for (const Choice& choice : choices)
	{
		INFO(choice.control << " " << choice.after);
		const Json channel = window.channel(choice.track).at("id");
		Json before = choice.track == midi
			? Json{{"device", choice.device}, {"bank", nullptr}, {"program", nullptr}, {"midiChannel", nullptr}}
			: Json::object();
		before["channel"] = channel;
		before[choice.key] = choice.before;
		window.call("channel.set", before);
		window.list.select(
			choice.all ? std::vector<uint64_t>{choice.track, other} : std::vector<uint64_t>{choice.track});
		const bool button = choice.after.is_boolean();
		std::string tag = button ? "button" : "select";
		if (choice.control == "bank")
			tag = "textdisplay";
		const std::string selector = ".inspector " + tag + "[control=" + choice.control + "]";
		REQUIRE(window.app.waitUntil([&] { return binding.waiting() == 0; }));
		const int64_t position = window.historyPosition();
		const uint64_t answers = window.display.answers();
		// A track change asks the display for a whole-project read, held ahead of the user's choice. The second
		// hold lets that read answer while the choice's command is still queued, without a timing assumption.
		window.call("track.set", {{"track", choice.track}, {"name", "Reading " + std::to_string(held)}});
		holder.send("test.hold");
		REQUIRE(holds.waitEntered(++held));
		REQUIRE(window.app.waitUntil([&] { return binding.waiting("project.get") != 0; }));
		holder.send("test.hold");
		if (button)
		{
			window.click(selector);
		}
		else if (choice.control == "bank")
		{
			window.type(selector, choice.shown);
		}
		else
		{
			window.click(selector);
			const Json options = test::selectOptions(window.app, selector);
			const auto picked = std::find_if(
				options.begin(), options.end(), [&](const Json& option) { return option.at("value") == choice.shown; });
			REQUIRE(picked != options.end());
			const auto selected = std::find_if(
				options.begin(), options.end(), [](const Json& option) { return option.at("selected").get<bool>(); });
			REQUIRE(selected != options.end());
			const auto distance = std::distance(options.begin(), picked) - std::distance(options.begin(), selected);
			const std::string down = choice.all ? "Shift+Alt+Down" : "Down";
			const std::string keyName = distance < 0 ? "Up" : down;
			for (std::ptrdiff_t moved = 0; moved < std::abs(distance); ++moved)
				window.app.ui().key(std::nullopt, keyName);
			window.click(selector);
		}
		const auto stays = [&]
		{
			return button ? hasClass(window.app, selector, "checked")
						  : attribute(window.app, selector, "value") == choice.shown;
		};
		CHECK(stays());
		holds.release(held);
		REQUIRE(holds.waitEntered(++held));
		REQUIRE(window.app.waitUntil([&] { return window.display.answers() > answers; }));
		CHECK(stays());
		window.list.select({other});
		REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Other"));
		if (choice.all)
			CHECK(attribute(window.app, selector, "value") == choice.shown);
		window.list.select({choice.track});
		REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Reading " + std::to_string(held - 2)));
		CHECK(stays());
		holds.release(held);
		REQUIRE(window.app.waitUntil([&] { return binding.waiting() == 0; }));
		CHECK(window.channel(choice.track).at(choice.key) == choice.after);
		if (!choice.device.empty())
			CHECK(window.channel(choice.track).at("bank") == 7);
		if (choice.all)
			CHECK(window.channel(other).at(choice.key) == choice.after);
		CHECK(stays());
		// Keyboard list steps each undo separately; a text edit or a button is one step.
		CHECK(window.historyPosition() > position);
		window.call("channel.set", {{"channel", channel}, {choice.key, choice.before}});
		REQUIRE(window.app.waitUntil([&] { return !stays(); }));
	}
}

TEST_CASE("the inspector's refused routing choice shows the engine's output again", "[ui]")
{
	test::CommandHolds holds;
	Window window;
	const test::ReleaseHolds releaseHolds{holds};
	window.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(window.app.engine(), "holder");
	const uint64_t bus = window.addTrack({{"type", "group"}, {"name", "Bus"}});
	const uint64_t group = window.addTrack({{"type", "group"}});
	const Json channel = window.channel(bus).at("id");
	const Json groupChannel = window.channel(group).at("id");
	window.call("channel.set", {{"channel", channel}, {"output", 0}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 2; }));
	window.list.select({bus});
	const std::string selector = ".inspector select[control=output]";
	REQUIRE(window.shows(selector, "0"));
	const int64_t position = window.historyPosition();
	window.click(selector);
	window.app.screenshot("inspector-stale-output-list", {200, 200});
	Rml::Element* option = nullptr;
	Rml::Context& context = window.app.main().context();
	for (int i = 0; i < context.GetNumDocuments(); ++i)
		if (auto* select =
				dynamic_cast<Rml::ElementFormControlSelect*>(context.GetDocument(i)->QuerySelector(selector)))
			for (int index = 0; index < select->GetNumOptions(); ++index)
				if (select->GetOption(index)->GetAttribute<Rml::String>("value", "") == groupChannel.dump())
					option = select->GetOption(index);
	REQUIRE(option != nullptr);
	const Rml::Vector2f at =
		option->GetAbsoluteOffset(Rml::BoxArea::Border) + (option->GetBox().GetSize(Rml::BoxArea::Border) / 2.0F);
	// Another client's reroute goes before the choice, while the hold keeps the open list at its old options.
	// The choice would then close a routing loop, so the engine must refuse it.
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	holder.send("channel.set", {{"channel", groupChannel}, {"output", channel}});
	window.app.ui().click(std::nullopt,
		{"", 0, ui::Point{static_cast<int>(std::lround(at.x)), static_cast<int>(std::lround(at.y))}},
		ui::MouseButton::Left, 1, {});
	CHECK(attribute(window.app, selector, "value") == groupChannel.dump());
	holds.release(1);
	REQUIRE(window.app.waitUntil([&] { return window.app.appUi().binding().waiting() == 0; }));
	CHECK(window.shows(selector, "0"));
	CHECK(window.channel(bus).at("output") == 0);
	CHECK(window.historyPosition() == position + 1); // only the other client's reroute
	const Json log = window.call("engine.commandLog").at("commands");
	CHECK(std::any_of(log.begin(), log.end(),
		[](const Json& entry) { return entry.at("command") == "history.transaction" && entry.contains("error"); }));
}

TEST_CASE("the inspector's volume and pan fields dragged while the engine answers late follow the mouse", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 1; }));
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));

	for (const auto& [control, key, scale] : {std::tuple{"volume", "volume", 1.0}, std::tuple{"pan", "pan", 100.0}})
	{
		INFO(control);
		const std::string field = ".inspector valuefield[control=" + std::string(control) + "]";
		const int64_t position = window.historyPosition();
		test::LateDrag drag(window.app, std::nullopt, field);
		const double dragged = drag.move(15, 1);
		CHECK(dragged < -4.0);
		drag.release();
		// The engine and the field agree on where the mouse left it, in one undo step.
		const std::string name = key;
		const double wanted = dragged / scale;
		REQUIRE(window.app.waitUntil(
			[&] { return window.channel(audio).at(name).get<double>() == Catch::Approx(wanted).margin(1e-5); }));
		window.app.shell().step(std::chrono::milliseconds(0));
		CHECK(drag.value() == Catch::Approx(dragged).margin(1e-5));
		CHECK(window.historyPosition() == position + 1);
	}

	// Wheel turns too.
	const std::string pan = ".inspector valuefield[control=pan]";
	const int64_t position = window.historyPosition();
	const double turned = test::lateSteps(window.app, std::nullopt, pan, 10, -1,
		[&] { window.app.ui().wheel(std::nullopt, {pan, 0, std::nullopt}, 0.0F, -1.0F); });
	REQUIRE(window.app.waitUntil([&] { return window.channel(audio).at("pan") == Catch::Approx(turned / 100.0); }));
	CHECK(window.historyPosition() == position + 1);

	// Without a gesture, a value set through MCP shows at once.
	window.call("channel.set", {{"channel", window.channel(audio).at("id")}, {"volume", -12.0}, {"pan", 0.25}});
	CHECK(window.shows(".inspector valuefield[control=volume]", "-12"));
	CHECK(window.shows(".inspector valuefield[control=pan]", "25"));
}

TEST_CASE(
	"the inspector's dragged volume stays while it shows a project from before the drag's last step again", "[ui]")
{
	test::CommandHolds holds; // declared before the window: its engine's command thread waits in hold()
	Window window;
	const test::ReleaseHolds releaseHolds{holds};
	window.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(window.app.engine(), "holder");
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	const uint64_t other = window.addTrack({{"type", "audio"}, {"name", "Bass"}});
	window.call("channel.set", {{"channel", window.channel(other).at("id")}, {"volume", 4.0}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 2; }));
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	const Json channel = window.channel(audio).at("id");
	// The volume in the project that the event display, and with it the inspector, shows.
	const auto shown = [&]
	{
		const Json& channels = window.display.project().at("channels");
		const auto found = std::find_if(
			channels.begin(), channels.end(), [&channel](const Json& each) { return each.at("id") == channel; });
		REQUIRE(found != channels.end());
		return found->at("volume").get<double>();
	};

	// A drag while the engine answers late. Once no step of it is out, its last one goes at once, here behind a hold:
	// the display shows the project from before the last step until the test lets the engine go on (#1305). A step
	// the engine took brings its channel.changed, which the display's project takes before the answer (#1881).
	const std::string field = ".inspector valuefield[control=volume]";
	ui::EngineBinding& binding = window.app.appUi().binding();
	test::LateDrag drag(window.app, std::nullopt, field);
	drag.move(15, 1);
	REQUIRE(window.app.waitUntil([&] { return binding.waiting("history.transaction") == 0; }));
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	drag.nudge(1);
	const double dragged = drag.value();
	drag.release(false);
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(binding.waiting("history.transaction") != 0);
	REQUIRE(shown() != Catch::Approx(dragged).margin(1e-5));
	CHECK(drag.value() == Catch::Approx(dragged).margin(1e-5));

	// Another audio track shows its own volume in the same field, and back on the dragged one that older project shows
	// again: the field shows where the drag left it, not the other track's volume (#1421).
	window.list.select({other});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Bass"));
	CHECK(window.shows(field, "4"));
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	CHECK(drag.value() == Catch::Approx(dragged).margin(1e-5));

	// The engine's value once it took the last step agrees with it.
	holds.release(1);
	REQUIRE(window.app.waitUntil([&] { return shown() == Catch::Approx(dragged).margin(1e-5); }));
	CHECK(window.channel(audio).at("volume").get<double>() == Catch::Approx(dragged).margin(1e-5));
	CHECK(drag.value() == Catch::Approx(dragged).margin(1e-5));
}

TEST_CASE("the info line's volume turned or dragged while the engine answers late follows the mouse", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"timeBase", "linear"}});
	const Json media =
		window.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = window.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const uint64_t event =
		window
			.call("audioEvent.add", {{"track", audio}, {"clip", clip.at("id")}, {"position", 96000}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("audioEvents").size() == 1; }));
	window.display.select({event});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "take"));
	const std::string field = "#info-line valuefield[field=volume]";
	const auto volume = [&] { return window.find("audioEvents", event).at("volume").get<double>(); };

	// Wheel turns, which the field doesn't hold as it holds a drag: the project read after each step's history.changed
	// is older than the step that came after it (#716).
	int64_t position = window.historyPosition();
	const double turned = test::lateSteps(window.app, std::nullopt, field, 10, 1,
		[&] { window.app.ui().wheel(std::nullopt, {field, 0, std::nullopt}, 0.0F, 1.0F); });
	REQUIRE(window.app.waitUntil([&] { return volume() == Catch::Approx(turned).margin(1e-5); }));
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(test::controlValue(window.app, std::nullopt, field) == Catch::Approx(turned).margin(1e-5));
	CHECK(window.historyPosition() == position + 1);

	// A drag.
	window.app.ui().move(
		std::nullopt, {"#info-line textdisplay[field=name]", 0, std::nullopt}); // the wheel's gesture ends
	position = window.historyPosition();
	test::LateDrag drag(window.app, std::nullopt, field);
	const double dragged = drag.move(15, 1);
	CHECK(dragged < turned);
	drag.release();
	REQUIRE(window.app.waitUntil([&] { return volume() == Catch::Approx(dragged).margin(1e-5); }));
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(drag.value() == Catch::Approx(dragged).margin(1e-5));
	CHECK(window.historyPosition() == position + 1);
}

TEST_CASE(
	"the info line's volume turned on one event, then on the next with the mouse still over it: two undo steps", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"timeBase", "linear"}});
	const Json media =
		window.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = window.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const auto add = [&](int64_t position)
	{
		return window
			.call("audioEvent.add",
				{{"track", audio}, {"clip", clip.at("id")}, {"position", position}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t first = add(96000);
	const uint64_t second = add(192000);
	const auto volume = [&window](uint64_t id) { return window.find("audioEvents", id).at("volume").get<double>(); };
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("audioEvents").size() == 2; }));
	const std::string field = "#info-line valuefield[field=volume]";
	const auto wheel = [&] { window.app.ui().wheel(std::nullopt, {field, 0, std::nullopt}, 0.0F, 1.0F); };
	window.display.select({first});
	REQUIRE(window.shows(field, "0"));
	const int64_t position = window.historyPosition();

	// One wheel gesture: the mouse stays over the field while the next event is selected.
	wheel();
	REQUIRE(window.app.waitUntil([&] { return volume(first) != 0.0; }));
	const double turned = volume(first);
	window.display.select({second});
	REQUIRE(window.shows(field, "0")); // the second one's, not the turned first one's
	wheel();
	REQUIRE(window.app.waitUntil([&] { return volume(second) != 0.0; }));

	// Each event's change is an undo step of its own.
	CHECK(window.historyPosition() == position + 2);
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return volume(second) == 0.0; }));
	CHECK(volume(first) == turned);
}

TEST_CASE("the info line shows another event's own volume while a dragged one's last step is out, and back on the "
		  "dragged one, alone or with the other, the drag's",
	"[ui]")
{
	test::CommandHolds holds; // declared before the window: its engine's command thread waits in hold()
	Window window;
	const test::ReleaseHolds releaseHolds{holds};
	// Without the inspector: it reads the in-place editors (editor.inPlace, not a query) for each history.changed,
	// which sends a waiting step at once, before the display's read for the step before.
	window.app.appUi().docking().setTabHidden("inspector", true);
	window.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(window.app.engine(), "holder");
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"timeBase", "linear"}});
	const Json media =
		window.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = window.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const auto addEvent = [&](int64_t at)
	{
		return window
			.call("audioEvent.add", {{"track", audio}, {"clip", clip.at("id")}, {"position", at}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t dragged = addEvent(96000);
	const uint64_t other = addEvent(192000);
	window.call("audioEvent.set", {{"event", other}, {"volume", 3.0}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("audioEvents").size() == 2; }));
	window.display.select({dragged});
	const std::string field = "#info-line valuefield[field=volume]";
	REQUIRE(window.shows(field, "0"));
	ui::EngineBinding& binding = window.app.appUi().binding();
	// The dragged event's volume in the project that the event display, and with it the info line, shows.
	const auto shown = [&]
	{
		const Json& events = window.display.project().at("audioEvents");
		const auto found = std::find_if(
			events.begin(), events.end(), [dragged](const Json& each) { return each.at("id") == dragged; });
		REQUIRE(found != events.end());
		return found->at("volume").get<double>();
	};

	// A drag while the engine answers late, and two steps while the test holds the engine: the first goes behind the
	// hold, the last waits in the binding.
	test::LateDrag drag(window.app, std::nullopt, field);
	drag.move(15, 1);
	// Once the reads after it, and what they send, are answered: no other command goes out while the steps wait.
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return binding.waiting("history.transaction") == 0 && binding.waiting("project.get") == 0 &&
				binding.waiting("editor.inPlace") == 0;
		}));
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	drag.nudge(1);
	drag.nudge(1);
	const double value = drag.value();
	drag.release(false);
	REQUIRE(binding.waiting("history.transaction") == 1);
	// The other event, asked for (event.get), a query, so before the last step. A second hold after that question
	// keeps the project read that the display sends for the first step's history.changed out, and the last step
	// goes behind it.
	window.display.select({other});
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(binding.waiting("event.get") != 0);
	holder.send("test.hold");
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	CHECK(window.shows(field, "3")); // its own, not the dragged event's
	REQUIRE(binding.waiting("project.get") != 0);

	// Back on the dragged event, alone or with the other one, asked for after the last step. A third hold keeps the
	// project read after the last step out: the display shows the read after the first one, and the field where the
	// drag left it, not the other event's volume (#1421).
	const auto heldBehindLastStep = [&](std::vector<uint64_t> events)
	{
		window.display.select(std::move(events));
		window.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(binding.waiting("event.get") != 0);
		holder.send("test.hold");
		holds.release(2);
		REQUIRE(holds.waitEntered(3));
		CHECK(window.app.waitUntil([&] { return drag.value() == Catch::Approx(value).margin(1e-5); }));
		REQUIRE(binding.waiting("history.transaction") == 0);
		REQUIRE(binding.waiting("project.get") != 0);
		REQUIRE(shown() != Catch::Approx(value).margin(1e-5));
	};
	const auto volume = [&](uint64_t event) { return window.find("audioEvents", event).at("volume").get<double>(); };

	SECTION("alone")
	{
		heldBehindLastStep({dragged});

		// The read after the last step agrees with it, and so does the engine.
		holds.release(3);
		REQUIRE(window.app.waitUntil([&] { return shown() == Catch::Approx(value).margin(1e-5); }));
		CHECK(drag.value() == Catch::Approx(value).margin(1e-5));
		CHECK(volume(dragged) == Catch::Approx(value).margin(1e-5));
		CHECK(volume(other) == 3.0);
	}

	SECTION("with the other event, one wheel turn moves each by the turn's step from what it shows (#1632)")
	{
		heldBehindLastStep({dragged, other});
		window.app.ui().wheel(std::nullopt, {field, 0, std::nullopt}, 0.0F, 1.0F);
		const double turn = drag.value() - value;
		REQUIRE(turn != Catch::Approx(0.0).margin(1e-5));

		// From where the drag left the dragged event, not from the project's older value: the other event moves by
		// the turn alone, not also by what the project still lacks of the dragged event's volume.
		holds.release(3);
		REQUIRE(window.app.waitUntil([&] { return volume(dragged) == Catch::Approx(value + turn).margin(1e-4); }));
		CHECK(window.app.waitUntil([&] { return volume(other) == Catch::Approx(3.0 + turn).margin(1e-4); }));
	}
}

TEST_CASE("the info line shows another part's own transpose while a dragged selection's last step is out, and one "
		  "dragged part, alone or with the other, the drag's",
	"[ui]")
{
	test::CommandHolds holds; // declared before the window: its engine's command thread waits in hold()
	Window window;
	const test::ReleaseHolds releaseHolds{holds};
	// Without the inspector: it reads the in-place editors (editor.inPlace, not a query) for each history.changed,
	// which sends a waiting step at once, before the display's read for the step before.
	window.app.appUi().docking().setTabHidden("inspector", true);
	window.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(window.app.engine(), "holder");
	const uint64_t keys = window.addTrack({{"type", "instrument"}, {"name", "Keys"}});
	const uint64_t first = window.addPart(keys, 0, 4 * g_quarter, "First");
	const uint64_t second = window.addPart(keys, 4 * g_quarter, 4 * g_quarter, "Second");
	const uint64_t other = window.addPart(keys, 8 * g_quarter, 4 * g_quarter, "Other");
	window.call("midiPart.set", {{"part", other}, {"transpose", 5}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 3; }));
	window.display.select({first, second});
	const std::string field = "#info-line valuefield[field=transpose]";
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "First"));
	REQUIRE(window.shows(field, "0"));
	ui::EngineBinding& binding = window.app.appUi().binding();
	// The first part's transpose in the project that the event display, and with it the info line, shows.
	const auto shown = [&]
	{
		const Json& parts = window.display.project().at("midiParts");
		const auto found =
			std::find_if(parts.begin(), parts.end(), [first](const Json& each) { return each.at("id") == first; });
		REQUIRE(found != parts.end());
		return found->value("transpose", 0);
	};

	// A drag of both parts' transpose while the engine answers late, and two steps while the test holds the engine:
	// the first goes behind the hold, the last waits in the binding.
	test::LateDrag drag(window.app, std::nullopt, field);
	drag.move(5, 1);
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return binding.waiting("history.transaction") == 0 && binding.waiting("project.get") == 0 &&
				binding.waiting("editor.inPlace") == 0;
		}));
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	drag.nudge(1);
	drag.nudge(1);
	const auto value = static_cast<double>(std::lround(drag.value())); // the field shows the whole semitones sent
	drag.release(false);
	REQUIRE(binding.waiting("history.transaction") == 1);
	// The other part, asked for (event.get), a query, so before the last step. A second hold after that question
	// keeps the project read that the display sends for the first step's history.changed out, and the last step
	// goes behind it.
	window.display.select({other});
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(binding.waiting("event.get") != 0);
	holder.send("test.hold");
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Other"));
	CHECK(window.shows(field, "5")); // its own, not the dragged parts'
	REQUIRE(binding.waiting("project.get") != 0);

	// The first dragged part, asked for after the last step, alone or with the other one. A third hold keeps the
	// project read after the last step out: the display shows the read after the first one, and the field where the
	// drag left the part, though the drag changed it with another part selected (#1471).
	const auto heldBehindLastStep = [&](std::vector<uint64_t> parts)
	{
		window.display.select(std::move(parts));
		window.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(binding.waiting("event.get") != 0);
		holder.send("test.hold");
		holds.release(2);
		REQUIRE(holds.waitEntered(3));
		REQUIRE(window.shows("#info-line textdisplay[field=name]", "First"));
		CHECK(window.app.waitUntil([&] { return drag.value() == value; }));
		REQUIRE(binding.waiting("history.transaction") == 0);
		REQUIRE(binding.waiting("project.get") != 0);
		REQUIRE(shown() != value);
	};

	SECTION("alone")
	{
		heldBehindLastStep({first});

		// The read after the last step agrees with it, and so does the engine, for both dragged parts.
		holds.release(3);
		REQUIRE(window.app.waitUntil([&] { return shown() == value; }));
		CHECK(drag.value() == value);
		CHECK(window.part(first).value("transpose", 0) == value);
		CHECK(window.part(second).value("transpose", 0) == value);
		CHECK(window.part(other).value("transpose", 0) == 5);
	}

	SECTION("with the other part, one wheel turn moves each by one from what it shows (#1632)")
	{
		heldBehindLastStep({first, other});
		window.app.ui().wheel(std::nullopt, {field, 0, std::nullopt}, 0.0F, 1.0F);
		const double turn = static_cast<double>(std::lround(drag.value())) - value;
		REQUIRE(std::abs(turn) == 1.0);

		// From where the drag left the first part, not from the project's older value.
		holds.release(3);
		REQUIRE(window.app.waitUntil([&] { return window.part(first).value("transpose", 0) == value + turn; }));
		CHECK(window.app.waitUntil([&] { return window.part(other).value("transpose", 0) == 5 + turn; }));
		CHECK(window.part(second).value("transpose", 0) == value);
	}
}

TEST_CASE("the info line shows another note's own velocity while a dragged note's last step is out, and back on the "
		  "dragged one, alone or with the other, the drag's",
	"[ui]")
{
	test::CommandHolds holds; // declared before the window: its engine's command thread waits in hold()
	Window window;
	const test::ReleaseHolds releaseHolds{holds};
	// Without the inspector: it reads the in-place editors (editor.inPlace, not a query) for each history.changed,
	// which sends a waiting step at once, before the display's read for the step before.
	window.app.appUi().docking().setTabHidden("inspector", true);
	window.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(window.app.engine(), "holder");
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t part = window.addPart(midi, 0, 4 * g_quarter, "Keys");
	const Json added = window.call("note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 100.0 / 127.0}}}}});
	const uint64_t dragged = added.at("notes").at(0).at("id").get<uint64_t>();
	const uint64_t other = added.at("notes").at(1).at("id").get<uint64_t>();
	const std::string editor = "inPlace:" + std::to_string(midi);
	window.call("editor.inPlace", {{"tracks", {midi}}, {"open", true}});
	REQUIRE(window.app.waitUntil([&] { return window.part(part).at("notes").size() == 2; }));
	const auto selection = [&](uint64_t note) { return Json::array({{{"part", part}, {"note", note}}}); };
	window.call("editor.set", {{"editor", editor}, {"selection", selection(dragged)}});
	const std::string field = "#info-line valuefield[field=velocity]";
	REQUIRE(window.shows("#info-line textdisplay[field=pitch]", "C3"));
	REQUIRE(window.shows(field, "64"));
	ui::EngineBinding& binding = window.app.appUi().binding();
	// The dragged note's velocity, 0-127, in the project that the event display, and with it the info line, shows.
	const auto shown = [&]
	{
		for (const Json& each : window.display.project().at("midiParts"))
			if (each.at("id") == part)
				for (const Json& note : each.at("notes"))
					if (note.at("id") == dragged)
						return static_cast<double>(std::lround(note.at("velocity").get<double>() * 127.0));
		return -1.0; // gone
	};

	// A drag while the engine answers late, and two steps while the test holds the engine: the first goes behind the
	// hold, the last waits in the binding.
	test::LateDrag drag(window.app, std::nullopt, field);
	drag.move(5, 1);
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return binding.waiting("history.transaction") == 0 && binding.waiting("project.get") == 0 &&
				binding.waiting("editor.inPlace") == 0;
		}));
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	drag.nudge(1);
	drag.nudge(1);
	const auto value = static_cast<double>(std::lround(drag.value())); // the field shows whole velocities sent
	drag.release(false);
	REQUIRE(binding.waiting("history.transaction") == 1);
	// The other note, selected behind the first step. A second hold after it keeps the project read that the display
	// sends for the first step's history.changed out, and the last step goes behind it.
	holder.send("editor.set", {{"editor", editor}, {"selection", selection(other)}});
	holder.send("test.hold");
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	REQUIRE(window.shows("#info-line textdisplay[field=pitch]", "E3"));
	CHECK(window.shows(field, "100")); // its own, not the dragged note's (#1550)
	REQUIRE(binding.waiting("project.get") != 0);

	// Back on the dragged note, alone or with the other one, after the last step. A third hold keeps the project
	// read after the last step out: the display shows the read after the first one, and the field where the drag
	// left the note.
	const auto heldBehindLastStep = [&](Json notes)
	{
		holder.send("editor.set", {{"editor", editor}, {"selection", std::move(notes)}});
		holder.send("test.hold");
		holds.release(2);
		REQUIRE(holds.waitEntered(3));
		REQUIRE(window.shows("#info-line textdisplay[field=pitch]", "C3"));
		CHECK(window.app.waitUntil([&] { return drag.value() == value; }));
		REQUIRE(binding.waiting("history.transaction") == 0);
		REQUIRE(binding.waiting("project.get") != 0);
		REQUIRE(shown() != value);
	};
	// Each note's velocity, 0-127, in the engine.
	const auto velocities = [&]
	{
		std::map<uint64_t, double> found;
		const Json notes = window.part(part); // the temporary must outlive the loop over its notes
		for (const Json& note : notes.at("notes"))
			found[note.at("id").get<uint64_t>()] =
				static_cast<double>(std::lround(note.at("velocity").get<double>() * 127.0));
		return found;
	};

	SECTION("alone")
	{
		heldBehindLastStep(selection(dragged));

		// The read after the last step agrees with it, and so does the engine; the other note kept its own.
		holds.release(3);
		REQUIRE(window.app.waitUntil([&] { return shown() == value; }));
		CHECK(drag.value() == value);
		CHECK(window.shows(field, std::to_string(std::lround(value))));
		CHECK(velocities() == std::map<uint64_t, double>{{dragged, value}, {other, 100.0}});
	}

	SECTION("with the other note, one wheel turn moves each by one from what it shows (#1632)")
	{
		Json both = selection(dragged);
		both.push_back({{"part", part}, {"note", other}});
		heldBehindLastStep(std::move(both));
		window.app.ui().wheel(std::nullopt, {field, 0, std::nullopt}, 0.0F, 1.0F);
		const double turn = static_cast<double>(std::lround(drag.value())) - value;
		REQUIRE(std::abs(turn) == 1.0);

		// From where the drag left the dragged note, not from the project's older value.
		holds.release(3);
		CHECK(window.app.waitUntil([&]
			{ return velocities() == std::map<uint64_t, double>{{dragged, value + turn}, {other, 100.0 + turn}}; }));
	}
}

TEST_CASE("the info line's note velocity turned on one note, then on the next with the mouse still over it: two "
		  "undo steps",
	"[ui]")
{
	Window window;
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t part = window.addPart(midi, 0, 4 * g_quarter, "Keys");
	const Json added = window.call("note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.5}},
					{{"position", g_quarter}, {"length", g_quarter}, {"pitch", 64}, {"velocity", 0.5}}}}});
	const uint64_t first = added.at("notes").at(0).at("id").get<uint64_t>();
	const uint64_t second = added.at("notes").at(1).at("id").get<uint64_t>();
	const std::string editor = "inPlace:" + std::to_string(midi);
	window.call("editor.inPlace", {{"tracks", {midi}}, {"open", true}});
	const auto velocity = [&](uint64_t id)
	{
		const Json shown = window.part(part); // the temporary must outlive the loop over its notes
		for (const Json& note : shown.at("notes"))
			if (note.at("id") == id)
				return note.at("velocity").get<double>();
		return -1.0; // gone
	};
	const auto select = [&](uint64_t note)
	{
		window.call("editor.set", {{"editor", editor}, {"selection", Json::array({{{"part", part}, {"note", note}}})}});
	};
	const std::string field = "#info-line valuefield[field=velocity]";
	const auto wheel = [&] { window.app.ui().wheel(std::nullopt, {field, 0, std::nullopt}, 0.0F, 1.0F); };
	select(first);
	REQUIRE(window.shows("#info-line textdisplay[field=pitch]", "C3"));
	REQUIRE(window.shows(field, "64"));
	const int64_t position = window.historyPosition();
	const double untouched = velocity(second); // the engine keeps velocities in steps of 1/65535

	// One wheel gesture: the mouse stays over the field while the next note is selected.
	wheel();
	REQUIRE(window.app.waitUntil([&] { return velocity(first) != untouched; }));
	const double turned = velocity(first);
	select(second);
	REQUIRE(window.shows("#info-line textdisplay[field=pitch]", "E3"));
	REQUIRE(window.shows(field, "64")); // the second one's, not the turned first one's
	wheel();
	REQUIRE(window.app.waitUntil([&] { return velocity(second) != untouched; }));

	// Each note's change is an undo step of its own (#1550).
	CHECK(window.historyPosition() == position + 2);
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return velocity(second) == untouched; }));
	CHECK(velocity(first) == turned);
}

TEST_CASE("the info line's refused volume step shows the engine's value again", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"timeBase", "linear"}});
	const Json media =
		window.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = window.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const auto addEvent = [&](int64_t at)
	{
		return window
			.call("audioEvent.add", {{"track", audio}, {"clip", clip.at("id")}, {"position", at}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t first = addEvent(96000);
	const uint64_t second = addEvent(192000);
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("audioEvents").size() == 2; }));
	window.display.select({first, second});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "take"));
	const std::string field = "#info-line valuefield[field=volume]";
	REQUIRE(window.shows(field, "0"));
	const int64_t position = window.historyPosition();

	// Two wheel turns: the first step goes, the second waits for its answer. Removing one of the events in between
	// makes the engine refuse the second step: it changes an event that is gone.
	window.app.ui().wheel(std::nullopt, {field, 0, std::nullopt}, 0.0F, 1.0F);
	window.app.ui().wheel(std::nullopt, {field, 0, std::nullopt}, 0.0F, 1.0F);
	window.call("audioEvent.remove", {{"event", second}});
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const Json commands = window.call("engine.commandLog").at("commands");
			return std::any_of(commands.begin(), commands.end(), [](const Json& command)
				{ return command.at("command") == "history.transaction" && command.contains("error"); });
		}));
	// The refused step shows the events as they are again (m_loads = 0): the field shows the engine's volume, what
	// the first turn took the event that is left to, not the refused second turn's.
	CHECK(window.shows(field, "-0.5"));
	CHECK(window.find("audioEvents", first).at("volume") == -0.5);
	CHECK(window.historyPosition() == position + 2); // the gesture's step and the removal; the refused one left none
}

TEST_CASE("the inspector's output list leaves out the channels whose audio would come back", "[ui]")
{
	Window window;
	const uint64_t drums = window.addTrack({{"type", "group"}, {"name", "Drums"}});
	const uint64_t bus = window.addTrack({{"type", "group"}, {"name", "Bus"}});
	const uint64_t reverb = window.addTrack({{"type", "effect"}, {"name", "Reverb"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 3; }));
	const auto id = [&](uint64_t track) { return std::to_string(window.channel(track).at("id").get<uint64_t>()); };
	// The values of the output list's options.
	const auto options = [&]
	{
		std::vector<std::string> values;
		Rml::Context& context = window.app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(
					context.GetDocument(i)->QuerySelector(".inspector select[control=output]")))
				for (int option = 0; option < select->GetNumOptions(); ++option)
					values.push_back(select->GetOption(option)->GetAttribute<Rml::String>("value", ""));
		return values;
	};
	const auto lists = [&](const std::string& value)
	{
		const std::vector<std::string> values = options();
		return std::find(values.begin(), values.end(), value) != values.end();
	};

	// Drums play into Bus and send to Reverb, so neither Bus nor Reverb can play into Drums (the engine refuses
	// it); Reverb can still play into Bus.
	window.call("channel.set",
		{{"channel", window.channel(drums).at("id")}, {"output", window.channel(bus).at("id")},
			{"sends", {{{"send", 1}, {"destination", window.channel(reverb).at("id")}}}}});
	window.list.select({bus});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Bus"));
	CHECK(window.app.waitUntil([&] { return !lists(id(drums)) && lists(id(reverb)); }));
	window.list.select({reverb});
	REQUIRE(window.app.waitUntil([&] { return lists(id(bus)); }));
	CHECK(!lists(id(drums)));
	window.list.select({drums});
	REQUIRE(window.app.waitUntil([&] { return lists(id(reverb)); }));
	CHECK(lists(id(bus)));
}

TEST_CASE("the inspector's input list offers output busses and group and effect channels whose audio doesn't come back",
	"[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Guitar"}});
	const uint64_t drums = window.addTrack({{"type", "group"}, {"name", "Drums"}});
	const uint64_t reverb = window.addTrack({{"type", "effect"}, {"name", "Reverb"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 3; }));
	const auto id = [&](uint64_t track) { return std::to_string(window.channel(track).at("id").get<uint64_t>()); };
	// The project's busses: the input bus and the main mix.
	const Json busses = window.call("project.get").at("busses");
	REQUIRE(busses.size() == 2);
	REQUIRE(busses[0].at("direction") == "input");
	REQUIRE(busses[1].at("direction") == "output");
	const std::string in = std::to_string(busses[0].at("id").get<uint64_t>());
	const std::string out = std::to_string(busses[1].at("id").get<uint64_t>());
	// The values of the input list's options.
	const auto options = [&]
	{
		std::vector<std::string> values;
		Rml::Context& context = window.app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(
					context.GetDocument(i)->QuerySelector(".inspector select[control=input]")))
				for (int option = 0; option < select->GetNumOptions(); ++option)
					values.push_back(select->GetOption(option)->GetAttribute<Rml::String>("value", ""));
		return values;
	};

	// An audio track records from the input busses, and from the group and effect channels that don't play into it; the
	// main mix is where it plays (reference manual pp. 472-473).
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Guitar"));
	REQUIRE(
		window.app.waitUntil([&] { return options() == std::vector<std::string>{"0", in, id(drums), id(reverb)}; }));
	// Playing into Drums, it can record neither it nor the main mix its audio reaches through it.
	window.call(
		"channel.set", {{"channel", window.channel(audio).at("id")}, {"output", window.channel(drums).at("id")}});
	REQUIRE(window.app.waitUntil([&] { return options() == std::vector<std::string>{"0", in, id(reverb)}; }));
	// Disconnected, it can record the main mix and Drums. Sending to Reverb puts that one out, and the main mix its
	// audio reaches through Reverb: Reverb's audio holds the track's own.
	window.call("channel.set", {{"channel", window.channel(audio).at("id")}, {"output", 0}});
	REQUIRE(window.app.waitUntil(
		[&] { return options() == std::vector<std::string>{"0", in, out, id(drums), id(reverb)}; }));
	window.call("channel.set",
		{{"channel", window.channel(audio).at("id")},
			{"sends", {{{"send", 1}, {"destination", window.channel(reverb).at("id")}}}}});
	REQUIRE(window.app.waitUntil([&] { return options() == std::vector<std::string>{"0", in, id(drums)}; }));
}

TEST_CASE("the info line asks for the selection only while it shows", "[ui]")
{
	Window window;
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t part = window.addPart(midi, 0, 4 * g_quarter, "Intro");
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 1; }));
	window.display.select({part});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Intro"));

	window.app.appUi().docking().setVisible("project", "infoLine", false);
	window.app.shell().step(std::chrono::milliseconds(0));
	window.call("midiPart.set", {{"part", part}, {"name", "Verse"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts")[0].at("name") == "Verse"; }));
	CHECK_FALSE(window.app.waitUntil([&]
		{ return attribute(window.app, "#info-line textdisplay[field=name]", "value") == "Verse"; },
		std::chrono::milliseconds(300)));
	window.app.appUi().docking().setVisible("project", "infoLine", true);
	CHECK(window.shows("#info-line textdisplay[field=name]", "Verse"));
}

TEST_CASE("another project drops the inspector's edits in progress, and text fields keep their arrow keys", "[ui]")
{
	Window window;
	const test::TempDir folder;
	const std::string file = (folder.path() / "song.dawproject").string();
	const uint64_t vox = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	const uint64_t bass = window.addTrack({{"type", "audio"}, {"name", "Bass"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 2; }));
	window.call("project.save", {{"path", file}});
	window.list.select({bass});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Bass"));

	// Up and Down in the notepad stay there: the selected track doesn't change.
	window.click(".inspector textarea.notepad");
	window.app.ui().text(std::nullopt, "Double the chorus");
	for (const char* key : {"Up", "Down", "Down"})
		window.app.ui().key(std::nullopt, key);
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.list.selection() == std::vector<uint64_t>{bass});

	// Another client loads the project, whose tracks have the same ids: the notes typed are dropped, not saved to the
	// loaded project's track.
	const uint64_t loads = window.display.loads();
	window.call("project.load", {{"path", file}});
	REQUIRE(window.app.waitUntil([&] { return window.display.loads() > loads; }));
	CHECK(window.list.selection().empty()); // another project starts without a selection (#491)
	window.list.select({bass});
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Bass"));
	window.click(".inspector [row=volume] .inspector-label");
	CHECK_FALSE(window.app.waitUntil(
		[&] { return !window.channel(bass).value("notes", "").empty(); }, std::chrono::milliseconds(300)));

	// The same for a name being typed.
	window.click(".inspector textdisplay.inspector-name", ui::MouseButton::Left, 2);
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().text(std::nullopt, "Low End");
	window.app.ui().key(std::nullopt, "Up");
	window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(window.list.selection() == std::vector<uint64_t>{bass});
	const uint64_t reloads = window.display.loads();
	window.call("project.load", {{"path", file}});
	REQUIRE(window.app.waitUntil([&] { return window.display.loads() > reloads; }));
	window.list.select({bass});
	window.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Bass"));
	window.click(".inspector [row=volume] .inspector-label");
	CHECK_FALSE(window.app.waitUntil(
		[&] { return window.find("tracks", bass).at("name") != "Bass"; }, std::chrono::milliseconds(300)));
	CHECK(window.find("tracks", vox).at("name") == "Vox");
}

TEST_CASE("another project drops the info line's edit in progress", "[ui]")
{
	Window window;
	const test::TempDir folder;
	const std::string file = (folder.path() / "song.dawproject").string();
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t part = window.addPart(midi, 4 * g_quarter, 4 * g_quarter, "Intro");
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 1; }));
	window.call("project.save", {{"path", file}});
	window.display.select({part});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Intro"));

	// A name typed, not yet entered, when another client loads the project, whose part has the same id: the name is
	// dropped, not given to the loaded project's part when the field is left.
	window.click("#info-line textdisplay[field=name]", ui::MouseButton::Left, 2);
	window.app.ui().key(std::nullopt, "Mod+A");
	window.app.ui().text(std::nullopt, "Verse");
	window.app.shell().step(std::chrono::milliseconds(0));
	const uint64_t loads = window.display.loads();
	window.call("project.load", {{"path", file}});
	REQUIRE(window.app.waitUntil([&] { return window.display.loads() > loads && window.display.selection().empty(); }));
	window.display.select({part});
	// The info line emptied with the selection (#2960); its hidden fields keep their old values until it shows again.
	REQUIRE(window.app.waitUntil(
		[&] { return element(window.app, "#info-line textdisplay[field=start]").at("visible") == true; }));
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Intro"));
	window.click("#info-line textdisplay[field=start]");
	CHECK_FALSE(
		window.app.waitUntil([&] { return window.part(part).at("name") != "Intro"; }, std::chrono::milliseconds(300)));
}

TEST_CASE("the info line bounds typed start, end and length to the largest project position", "[ui]")
{
	Window window;
	const uint64_t midi = window.addTrack({{"type", "midi"}, {"timeBase", "linear"}});
	const uint64_t part = window.addPart(midi, 48000, 48000, "Part");
	window.call("project.set", {{"timeFormat", "seconds"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 1; }));
	window.display.select({part});
	REQUIRE(window.shows("#info-line textdisplay[field=start]", "0:00:01.000"));
	// The info line edits from the events it last showed. Typed while it still has the clamped length, the same length
	// would change nothing, so the next edit waits until it has shown the clamped length and then the undone one.
	const auto undo = [&]
	{
		REQUIRE(window.app.waitUntil(
			[&] { return attribute(window.app, "#info-line textdisplay[field=length]", "value") != "0:00:01.000"; }));
		window.call("history.undo");
		REQUIRE(window.app.waitUntil([&] { return window.part(part).at("length") == 48000; }));
		REQUIRE(window.shows("#info-line textdisplay[field=length]", "0:00:01.000"));
	};

	window.type("#info-line textdisplay[field=end]", "999999999999999");
	REQUIRE(window.app.waitUntil([&] { return window.part(part).at("length") == time::g_maxPosition - 48000; }));
	undo();
	window.type("#info-line textdisplay[field=length]", "999999999999999");
	REQUIRE(window.app.waitUntil([&] { return window.part(part).at("length") == time::g_maxPosition - 48000; }));
	undo();
	window.type("#info-line textdisplay[field=start]", "999999999999999");
	REQUIRE(window.app.waitUntil([&] { return window.part(part).at("position") == time::g_maxPosition; }));
}

TEST_CASE("the info line edits the selected MIDI parts' transpose and velocity, relatively or for all", "[ui]")
{
	Window window;
	window.app.setDpRatio(0.8F); // the info line's last fields fit CI's 1024 pixels
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t first = window.addPart(midi, 4 * g_quarter, 4 * g_quarter, "Intro");
	const uint64_t second = window.addPart(midi, 12 * g_quarter, 8 * g_quarter, "Verse");
	window.call("midiPart.set", {{"part", second}, {"transpose", 2}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 2; }));
	window.display.select({second, first});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#info-line", "multiple"); }));
	for (const char* field : {"transpose", "velocity"})
		CHECK_FALSE(hasClass(window.app, "#info-line [info-field=" + std::string(field) + "]", "unavailable"));
	REQUIRE(window.shows("#info-line valuefield[field=transpose]", "0"));

	// Relative to the first part's value: both by as much, as one undo step.
	const int64_t before = window.historyPosition();
	window.type("#info-line valuefield[field=transpose]", "3");
	REQUIRE(window.app.waitUntil([&] { return window.part(second).at("transpose") == 5; }));
	CHECK(window.part(first).at("transpose") == 3);
	CHECK(window.historyPosition() == before + 1);
	// With Ctrl the same for all, kept from -127 to 127 when relative.
	window.type("#info-line valuefield[field=velocity]", "-20", "Ctrl+Enter");
	REQUIRE(window.app.waitUntil([&] { return window.part(second).at("velocity") == -20; }));
	CHECK(window.part(first).at("velocity") == -20);
	window.call("midiPart.set", {{"part", second}, {"velocity", -120}});
	// The display has the other client's change before the edit, which is relative to it.
	REQUIRE(window.app.waitUntil(
		[&]
		{
			return window.display.project().at("midiParts")[1].at("velocity") == -120 ||
				window.display.project().at("midiParts")[0].at("velocity") == -120;
		}));
	REQUIRE(window.shows("#info-line valuefield[field=velocity]", "-20"));
	window.type("#info-line valuefield[field=velocity]", "-30");
	REQUIRE(window.app.waitUntil([&] { return window.part(first).at("velocity") == -30; }));
	CHECK(window.part(second).at("velocity") == -127);
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return window.part(first).at("velocity") == -20; }));
	CHECK(window.part(second).at("velocity") == -120);

	// Changes from another client show; markers have no transpose, audio events no velocity (#1555).
	window.call("midiPart.set", {{"part", first}, {"transpose", -7}});
	CHECK(window.shows("#info-line valuefield[field=transpose]", "-7"));
	const uint64_t audio = window.addTrack({{"type", "audio"}});
	const Json media =
		window.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const Json clip = window.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const uint64_t event =
		window.call("audioEvent.add", {{"track", audio}, {"clip", clip.at("id")}, {"position", 0}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	// The display drops ids it doesn't show yet from the selection, so it waits for the event first.
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("audioEvents").size() == 1; }));
	window.display.select({event});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "take"));
	CHECK_FALSE(hasClass(window.app, "#info-line [info-field=transpose]", "unavailable"));
	CHECK(hasClass(window.app, "#info-line [info-field=velocity]", "unavailable"));
}

TEST_CASE("the inspector's MIDI Modifiers section shows and changes the track's modifiers", "[ui]")
{
	Window window;
	const uint64_t keys = window.addTrack({{"type", "instrument"}, {"name", "Keys"}});
	const uint64_t vox = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 2; }));
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	CHECK_FALSE(hasClass(window.app, ".inspector [section=modifiers]", "unavailable"));
	// The sections above it closed, so that its controls are in view.
	for (const char* section : {"basics", "routing"})
		window.click(".inspector [section=" + std::string(section) + "] .section-header");
	const auto modifiers = [&] { return window.channel(keys).at("modifiers"); };

	// Hermode Tuning comes last, after the ranges (pp. 1100-1101).
	std::vector<std::string> controls;
	const std::function<void(const Json&)> collect = [&](const Json& node)
	{
		if (node.contains("attributes") && node.at("attributes").contains("control"))
			controls.push_back(node.at("attributes").at("control").get<std::string>());
		if (node.contains("children"))
			for (const Json& child : node.at("children"))
				collect(child);
	};
	collect(window.app.ui().dom(std::nullopt, ".inspector [section=modifiers]", -1).at("elements").at(0));
	const auto placeOf = [&](const char* control) { return std::find(controls.begin(), controls.end(), control); };
	REQUIRE(placeOf("modifiers-applyTuning") != controls.end());
	REQUIRE(placeOf("modifiers-useForAnalysis") != controls.end());
	REQUIRE(placeOf("modifiers-range-1-maximum") != controls.end());
	CHECK(placeOf("modifiers-applyTuning") > placeOf("modifiers-range-1-maximum"));
	CHECK(placeOf("modifiers-useForAnalysis") > placeOf("modifiers-range-1-maximum"));

	window.click(".inspector button[control=modifiers-bypass]");
	REQUIRE(window.app.waitUntil([&] { return modifiers().at("bypass") == true; }));
	REQUIRE(window.app.waitUntil(
		[&] { return hasClass(window.app, ".inspector button[control=modifiers-bypass]", "checked"); }));
	window.click(".inspector button[control=modifiers-applyTuning]");
	REQUIRE(window.app.waitUntil([&] { return modifiers().at("applyTuning") == true; }));
	window.click(".inspector button[control=modifiers-useForAnalysis]");
	REQUIRE(window.app.waitUntil([&] { return modifiers().at("useForAnalysis") == true; }));
	REQUIRE(window.app.waitUntil(
		[&] { return hasClass(window.app, ".inspector button[control=modifiers-useForAnalysis]", "checked"); }));
	window.click(".inspector button[control=modifiers-useForAnalysis]");
	REQUIRE(window.app.waitUntil([&] { return modifiers().at("useForAnalysis") == false; }));
	window.type(".inspector valuefield[control=modifiers-transpose]", "5");
	REQUIRE(window.app.waitUntil([&] { return modifiers().at("transpose") == 5; }));
	window.type(".inspector valuefield[control=modifiers-velocityShift]", "-12");
	REQUIRE(window.app.waitUntil([&] { return modifiers().at("velocityShift") == -12; }));
	// A fraction's numerator keeps its denominator.
	window.type(".inspector valuefield[control=modifiers-lengthCompression-1]", "4");
	REQUIRE(window.app.waitUntil([&] { return modifiers().at("lengthCompression") == Json{1, 4}; }));
	window.type(".inspector valuefield[control=modifiers-velocityCompression-0]", "3");
	REQUIRE(window.app.waitUntil([&] { return modifiers().at("velocityCompression") == Json{3, 1}; }));

	// The first generator's target is the choice after Off; positions show in ticks of 480 to a quarter note.
	window.click(".inspector select[control=modifiers-random-0-target]");
	window.app.ui().key(std::nullopt, "Down");
	window.click(".inspector select[control=modifiers-random-0-target]");
	REQUIRE(window.app.waitUntil([&] { return modifiers().at("random")[0].at("target") == "position"; }));
	REQUIRE(window.app.waitUntil(
		[&] { return attribute(window.app, ".inspector [control=modifiers-random-0-minimum]", "min") == "-480"; }));
	window.type(".inspector valuefield[control=modifiers-random-0-minimum]", "-120");
	REQUIRE(window.app.waitUntil(
		[&] { return modifiers().at("random")[0].at("minimum") == -120 * (time::g_ticksPerQuarter / 480); }));
	// A range: what channel.set refuses, a minimum above the maximum, shows as it is again.
	window.click(".inspector select[control=modifiers-range-1-target]");
	window.app.ui().key(std::nullopt, "Down");
	window.click(".inspector select[control=modifiers-range-1-target]");
	REQUIRE(window.app.waitUntil([&] { return modifiers().at("range")[1].at("target") == "velocityLimit"; }));
	window.type(".inspector valuefield[control=modifiers-range-1-maximum]", "100");
	REQUIRE(window.app.waitUntil([&] { return modifiers().at("range")[1].at("maximum") == 100; }));
	window.type(".inspector valuefield[control=modifiers-range-1-minimum]", "110");
	CHECK(window.shows(".inspector valuefield[control=modifiers-range-1-minimum]", "0"));
	CHECK(modifiers().at("range")[1].at("minimum") == 0);

	// Changes from another client show, and undo restores each change.
	window.call("channel.set", {{"channel", window.channel(keys).at("id")}, {"modifiers", {{"transpose", -3}}}});
	CHECK(window.shows(".inspector valuefield[control=modifiers-transpose]", "-3"));
	window.call("history.undo");
	REQUIRE(window.shows(".inspector valuefield[control=modifiers-transpose]", "5"));
	window.call("history.undo");
	CHECK(window.app.waitUntil([&] { return modifiers().at("range")[1].at("maximum") == 127; }));

	// Tracks without notes don't have it.
	window.list.select({vox});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	CHECK(hasClass(window.app, ".inspector [section=modifiers]", "unavailable"));
}

TEST_CASE("the inspector's range fields show note names for pitch ranges and numbers for velocity ranges", "[ui]")
{
	Window window;
	const uint64_t keys = window.addTrack({{"type", "instrument"}, {"name", "Keys"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 1; }));
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	for (const char* section : {"basics", "routing"})
		window.click(".inspector [section=" + std::string(section) + "] .section-header");
	const auto range = [&] { return window.channel(keys).at("modifiers").at("range")[0]; };
	const std::string target = ".inspector select[control=modifiers-range-0-target]";
	const std::string minimum = ".inspector valuefield[control=modifiers-range-0-minimum]";
	const std::string maximum = ".inspector valuefield[control=modifiers-range-0-maximum]";
	const auto shown = [&](const std::string& selector)
	{ return element(window.app, selector + " .valuefield-text").at("text").get<std::string>(); };
	const auto choose = [&](const char* key, int steps)
	{
		window.click(target);
		for (int i = 0; i < steps; ++i)
			window.app.ui().key(std::nullopt, key);
		window.click(target);
	};
	// Note Limit and Note Filter show pitches as names from C-2 to G8.
	choose("Down", 3);
	REQUIRE(window.app.waitUntil([&] { return range().at("target") == "noteLimit"; }));
	REQUIRE(window.app.waitUntil([&] { return shown(minimum) == "C-2"; }));
	CHECK(shown(maximum) == "G8");
	window.type(minimum, "C3");
	REQUIRE(window.app.waitUntil([&] { return range().at("minimum") == 60; }));
	CHECK(shown(minimum) == "C3");
	window.type(maximum, "d#3");
	REQUIRE(window.app.waitUntil([&] { return range().at("maximum") == 63; }));
	CHECK(shown(maximum) == "D#3");
	// A velocity range shows numbers instead, keeping the values.
	choose("Up", 2);
	REQUIRE(window.app.waitUntil([&] { return range().at("target") == "velocityLimit"; }));
	CHECK(shown(minimum) == "60");
	CHECK(shown(maximum) == "63");
	choose("Down", 3); // note filter
	REQUIRE(window.app.waitUntil([&] { return range().at("target") == "noteFilter"; }));
	CHECK(shown(minimum) == "C3");
	CHECK(shown(maximum) == "D#3");
}

TEST_CASE("Ctrl+Enter on the first part's untouched Transpose or Velocity takes its value for all", "[ui]")
{
	Window window;
	window.app.setDpRatio(0.8F); // the info line's last fields fit CI's 1024 pixels
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t first = window.addPart(midi, 4 * g_quarter, 4 * g_quarter, "Intro");
	const uint64_t second = window.addPart(midi, 12 * g_quarter, 8 * g_quarter, "Verse");
	window.call("midiPart.set", {{"part", first}, {"transpose", 3}, {"velocity", -8}});
	window.call("midiPart.set", {{"part", second}, {"transpose", -5}, {"velocity", 20}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 2; }));
	window.display.select({second, first});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#info-line", "multiple"); }));
	for (const auto& each : std::vector<std::pair<std::string, int>>{{"transpose", 3}, {"velocity", -8}})
	{
		const std::string& field = each.first;
		const int value = each.second;
		INFO(field);
		const std::string selector = "#info-line valuefield[field=" + field + "]";
		REQUIRE(window.shows(selector, std::to_string(value)));
		window.click(selector, ui::MouseButton::Left, 2);
		window.app.ui().key(std::nullopt, "Ctrl+Enter");
		REQUIRE(window.app.waitUntil([&] { return window.part(second).at(field) == value; }));
		CHECK(window.part(first).at(field) == value);
	}
}

TEST_CASE("a part held at its limit by a relative drag of the info line's Transpose ends where it started", "[ui]")
{
	Window window;
	const uint64_t midi = window.addTrack({{"type", "midi"}});
	const uint64_t first = window.addPart(midi, 4 * g_quarter, 4 * g_quarter, "Intro");
	const uint64_t second = window.addPart(midi, 12 * g_quarter, 8 * g_quarter, "Verse");
	window.call("midiPart.set", {{"part", second}, {"transpose", 120}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 2; }));
	window.display.select({first, second});
	REQUIRE(window.shows("#info-line textdisplay[field=name]", "Intro"));
	const std::string field = "#info-line valuefield[field=transpose]";
	REQUIRE(window.shows(field, "0"));

	// Up until the second part is held at 127, the project arriving after each step, and back down to the start.
	test::LateDrag drag(window.app, std::nullopt, field);
	int steps = 0;
	while (drag.value() < 10.0 && steps < 200)
	{
		drag.move(1, -1);
		++steps;
	}
	REQUIRE(drag.value() >= 10.0);
	REQUIRE(window.app.waitUntil([&] { return window.part(second).at("transpose") == 127; }));
	drag.move(steps, 1);
	drag.release();
	REQUIRE(window.app.waitUntil([&] { return window.part(first).at("transpose") == 0; }));
	CHECK(window.part(second).at("transpose") == 120);
}

TEST_CASE("an audio event held at 6 dB by a relative drag of the info line's volume ends where it started", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"timeBase", "linear"}});
	const Json media =
		window.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480000}})
			.at("media");
	const Json clip = window.call("clip.add", {{"media", media.at("id")}}).at("clip");
	const auto add = [&](int64_t position)
	{
		return window
			.call("audioEvent.add",
				{{"track", audio}, {"clip", clip.at("id")}, {"position", position}, {"length", 24000}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t first = add(0);
	const uint64_t second = add(48000);
	window.call("audioEvent.set", {{"event", second}, {"volume", 5.0}});
	const auto volume = [&](uint64_t id) { return window.find("audioEvents", id).at("volume").get<double>(); };
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("audioEvents").size() == 2; }));
	window.display.select({first, second});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, "#info-line", "multiple"); }));
	const std::string field = "#info-line valuefield[field=volume]";
	REQUIRE(window.app.waitUntil(
		[&]
		{
			const std::string shown = attribute(window.app, field, "value");
			return !shown.empty() && std::stod(shown) == 0.0;
		}));

	// Up until the second event is held at 6 dB, the project arriving after each step, and back down to the start.
	test::LateDrag drag(window.app, std::nullopt, field);
	int steps = 0;
	while (drag.value() < 2.0 && steps < 200)
	{
		drag.move(1, -1);
		++steps;
	}
	REQUIRE(drag.value() >= 2.0);
	REQUIRE(window.app.waitUntil([&] { return volume(second) == 6.0; }));
	drag.move(steps, 1);
	drag.release();
	REQUIRE(window.app.waitUntil([&] { return volume(first) == 0.0; }));
	CHECK(volume(second) == 5.0);
}

TEST_CASE("the inspector's random generators keep the values they show when their target changes unit", "[ui]")
{
	Window window;
	const uint64_t keys = window.addTrack({{"type", "instrument"}, {"name", "Keys"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 1; }));
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	for (const char* section : {"basics", "routing"})
		window.click(".inspector [section=" + std::string(section) + "] .section-header");
	const auto random = [&] { return window.channel(keys).at("modifiers").at("random")[1]; };
	const std::string target = ".inspector select[control=modifiers-random-1-target]";
	const std::string minimum = ".inspector valuefield[control=modifiers-random-1-minimum]";
	const std::string maximum = ".inspector valuefield[control=modifiers-random-1-maximum]";
	// Moves the target's choice by steps in its list: off, position, pitch, velocity, length.
	const auto choose = [&](const char* key, int steps)
	{
		window.click(target);
		for (int i = 0; i < steps; ++i)
			window.app.ui().key(std::nullopt, key);
		window.click(target);
	};
	constexpr int64_t perShown = time::g_ticksPerQuarter / 480;
	window.call("channel.set",
		{{"channel", window.channel(keys).at("id")},
			{"modifiers", {{"random", {Json::object(), {{"target", "pitch"}, {"minimum", -12}, {"maximum", 12}}}}}}});
	REQUIRE(window.shows(minimum, "-12"));

	// Pitch to Position: the same numbers in ticks of 480 to a quarter note, with the limits of ticks, as one undo
	// step.
	const int64_t position = window.historyPosition();
	choose("Up", 1);
	REQUIRE(window.app.waitUntil([&] { return random().at("target") == "position"; }));
	CHECK(random() == Json{{"target", "position"}, {"minimum", -12 * perShown}, {"maximum", 12 * perShown}});
	CHECK(window.historyPosition() == position + 1);
	CHECK(window.shows(minimum, "-12"));
	CHECK(window.shows(maximum, "12"));
	REQUIRE(window.app.waitUntil([&] { return attribute(window.app, maximum, "max") == "480"; }));

	// Length is in ticks too: the values stay; its maximum goes up to a quarter note.
	choose("Down", 3);
	REQUIRE(window.app.waitUntil([&] { return random().at("target") == "length"; }));
	CHECK(random().at("minimum") == -12 * perShown);
	window.type(maximum, "480");
	REQUIRE(window.app.waitUntil([&] { return random().at("maximum") == engine::midi::g_maxRandomTicks; }));

	// Back to Velocity: the numbers shown, kept within -127 to 127, which are its limits again.
	choose("Up", 1);
	REQUIRE(window.app.waitUntil([&] { return random().at("target") == "velocity"; }));
	CHECK(random() == Json{{"target", "velocity"}, {"minimum", -12}, {"maximum", 127}});
	CHECK(window.shows(minimum, "-12"));
	CHECK(window.shows(maximum, "127"));
	REQUIRE(window.app.waitUntil([&] { return attribute(window.app, minimum, "min") == "-127"; }));
	CHECK(attribute(window.app, maximum, "max") == "127");
}

TEST_CASE("a MIDI modifier or a part's transpose dragged back to where it started while the engine answers late ends "
		  "there",
	"[ui]")
{
	Window window;
	const uint64_t keys = window.addTrack({{"type", "instrument"}, {"name", "Keys"}});
	const uint64_t part = window.addPart(keys, 0, 4 * g_quarter, "Intro");
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("midiParts").size() == 1; }));
	window.list.select({keys});
	window.display.select({part});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	REQUIRE(window.shows("#info-line valuefield[field=transpose]", "0"));
	for (const char* section : {"basics", "routing"})
		window.click(".inspector [section=" + std::string(section) + "] .section-header");

	const auto dragBack = [&](const std::string& field, const std::function<int64_t()>& engineValue)
	{
		INFO(field);
		const int64_t position = window.historyPosition();
		// Down and back up to where it started before the UI hands on any answer: the project it shows still has the
		// value the drag ends at, while a step of the way is in flight and another waits.
		Rml::Context& context = window.app.main().context();
		const Json box = element(window.app, field).at("box");
		const int x = box.at("x").get<int>() + (box.at("width").get<int>() / 2);
		const int y = box.at("y").get<int>() + (box.at("height").get<int>() / 2);
		context.ProcessMouseMove(x, y, 0);
		context.ProcessMouseButtonDown(0, 0);
		for (int moved = 2; moved <= 12; moved += 2)
			context.ProcessMouseMove(x, y + moved, 0);
		CHECK(test::controlValue(window.app, std::nullopt, field) < 0.0);
		context.ProcessMouseMove(x, y, 0);
		context.ProcessMouseButtonUp(0, 0);
		CHECK(test::controlValue(window.app, std::nullopt, field) == 0.0);
		// The engine ends where the field does, not at a step of the way, and stays there: the gesture changed nothing
		// in the end, so it leaves at most one undo step.
		REQUIRE(window.app.waitUntil([&] { return engineValue() == 0; }));
		CHECK_FALSE(window.app.waitUntil([&] { return engineValue() != 0; }, std::chrono::milliseconds(300)));
		CHECK(window.historyPosition() - position <= 1);
		window.app.shell().step(std::chrono::milliseconds(0));
		CHECK(test::controlValue(window.app, std::nullopt, field) == 0.0);
	};
	dragBack(".inspector valuefield[control=modifiers-transpose]",
		[&] { return window.channel(keys).at("modifiers").at("transpose").get<int64_t>(); });
	dragBack(
		"#info-line valuefield[field=transpose]", [&] { return window.part(part).at("transpose").get<int64_t>(); });
}

TEST_CASE("the inspector chooses MIDI output ports and devices, including Shift+Alt routing", "[ui]")
{
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Synth");
	backend->addLoopback("Hidden");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	Window window(1200, std::move(backends));
	window.call("midi.setPort", {{"id", "Synth"}, {"input", false}, {"showAs", "Stage <Synth>"}});
	window.call("midi.setPort", {{"id", "Hidden"}, {"input", false}, {"visible", false}});
	const Json device = window.call("midiDevice.install", {{"name", "Rack"}, {"template", "gm"}}).at("device");
	window.call("midiDevice.set", {{"name", "Rack"}, {"banks", device.at("banks")}, {"output", "dummy/out/Synth"}});
	const uint64_t first = window.addTrack({{"type", "midi"}, {"name", "First"}});
	const uint64_t second = window.addTrack({{"type", "midi"}});
	const uint64_t instrument = window.addTrack({{"type", "instrument"}, {"name", "Instrument"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 3; }));
	window.list.select({first, second, instrument});
	const std::string output = ".inspector select[control=output]";
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "First"));
	const auto offered = [&](const std::string& value)
	{
		const Json options = test::selectOptions(window.app, output);
		return std::any_of(
			options.begin(), options.end(), [&](const Json& option) { return option.at("value") == value; });
	};
	REQUIRE(window.app.waitUntil([&] { return offered("dummy/out/Synth") && offered("device:Rack"); }));
	CHECK(!offered("dummy/out/Hidden"));
	window.choose(output, "dummy/out/Synth");
	REQUIRE(window.app.waitUntil([&] { return window.channel(first).at("midiPort") == "dummy/out/Synth"; }));
	CHECK(window.channel(second).at("midiPort").get<std::string>().empty());
	REQUIRE(window.shows(output, "dummy/out/Synth"));
	CHECK(test::selectedOption(window.app, output) == "Stage <Synth>");
	const int64_t before = window.historyPosition();
	window.choose(output, "device:Rack", {"shift", "alt"});
	REQUIRE(window.app.waitUntil([&] { return window.channel(second).at("device") == "Rack"; }));
	CHECK(window.channel(first).at("midiPort").get<std::string>().empty());
	CHECK(window.channel(first).at("output") == 0);
	CHECK(window.channel(instrument).at("output") != 0);
	CHECK(window.historyPosition() == before + 1);
	REQUIRE(window.shows(output, "device:Rack"));
	CHECK(test::selectOptions(window.app, ".inspector select[control=program]").size() > 128);
	window.call("history.undo");
	REQUIRE(window.shows(output, "dummy/out/Synth"));
	CHECK(window.channel(second).at("device").get<std::string>().empty());
	window.choose(output, "dummy/out/Synth", {"shift", "alt"});
	REQUIRE(window.app.waitUntil([&] { return window.channel(second).at("midiPort") == "dummy/out/Synth"; }));
	window.call("history.undo");
	REQUIRE(window.shows(output, "dummy/out/Synth"));
	CHECK(window.channel(second).at("midiPort").get<std::string>().empty());
	dummy.removeLoopback("Synth");
	window.call("midi.refresh");
	REQUIRE(window.app.waitUntil(
		[&] { return test::selectedOption(window.app, output).find("unavailable") != std::string::npos; }));
	dummy.addLoopback("Synth");
	window.call("midi.refresh");
	REQUIRE(window.app.waitUntil([&] { return test::selectedOption(window.app, output) == "Stage <Synth>"; }));
	window.choose(output, "0");
	REQUIRE(window.app.waitUntil([&] { return window.channel(first).at("midiPort").get<std::string>().empty(); }));
}

TEST_CASE("the inspector offers MIDI send ports by their display names", "[ui]")
{
	const bool instrument = GENERATE(false, true);
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Synth");
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	Window window(1200, std::move(backends));
	const uint64_t track = window.addTrack({{"type", instrument ? "instrument" : "midi"}, {"name", "Send"}});
	window.call("channel.set",
		{{"channel", window.channel(track).at("id")}, {"midiSends", {{"slots", {{{"effect", "arpeggiator"}}}}}}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 1; }));
	window.list.select({track});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Send"));
	for (const char* section : {"basics", "routing", "modifiers", "midiInserts"})
		window.click(".inspector [section=" + std::string(section) + "] .section-header");
	const std::string output = ".inspector select[control=midiSends-0-output]";
	REQUIRE(window.app.waitUntil([&] { return test::selectOptions(window.app, output).size() == 2; }));
	window.choose(output, "dummy/out/Synth");
	REQUIRE(window.app.waitUntil(
		[&] { return window.channel(track).at("midiSends").at("slots")[0].at("output") == "dummy/out/Synth"; }));
	window.call("history.undo");
	CHECK(window.shows(output, "0"));
}

TEST_CASE("the inspector routes a MIDI or instrument track's MIDI input from all MIDI inputs, the chord pads or a port",
	"[ui]")
{
	// Reference manual p. 1367: Chord Pads as the input routing (#1089); p. 348: a single MIDI input (#641).
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Keys");
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	Window window(1200, std::move(backends));
	const uint64_t keys = window.addTrack({{"type", "instrument"}, {"name", "Keys"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 1; }));
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	CHECK_FALSE(hasClass(window.app, ".inspector [row=input]", "unavailable"));
	REQUIRE(window.shows(".inspector select[control=input]", "all"));
	window.click(".inspector select[control=input]");
	window.app.ui().key(std::nullopt, "Down");
	window.click(".inspector select[control=input]");
	REQUIRE(window.app.waitUntil([&] { return window.channel(keys).at("midiInput") == "chordPads"; }));
	// Another client's choice shows.
	window.call("channel.set", {{"channel", window.channel(keys).at("id")}, {"midiInput", "none"}});
	CHECK(window.shows(".inspector select[control=input]", "none"));
	// The input ports come after Not Connected, by the names they show as.
	window.call("midi.setPort", {{"id", "Keys"}, {"input", true}, {"showAs", "My keys"}});
	const auto lists = [&]
	{
		Rml::Context& context = window.app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(
					context.GetDocument(i)->QuerySelector(".inspector select[control=input]")))
				for (int option = 0; option < select->GetNumOptions(); ++option)
					if (select->GetOption(option)->GetAttribute<Rml::String>("value", "") == "dummy/in/Keys")
						return select->GetOption(option)->GetInnerRML() == "My keys";
		return false;
	};
	REQUIRE(window.app.waitUntil(lists));
	window.click(".inspector select[control=input]");
	window.app.ui().key(std::nullopt, "Down");
	window.click(".inspector select[control=input]");
	REQUIRE(window.app.waitUntil([&] { return window.channel(keys).at("midiInput") == "dummy/in/Keys"; }));
	CHECK(window.shows(".inspector select[control=input]", "dummy/in/Keys"));
}

TEST_CASE(
	"Shift+Alt in the inspector's Input Routing sets the MIDI input of every selected MIDI or instrument track", "[ui]")
{
	// Reference manual p. 348 (#2182), in one undo step; the selected audio track has no MIDI input.
	Window window;
	const uint64_t keys = window.addTrack({{"type", "instrument"}, {"name", "Keys"}});
	const uint64_t bass = window.addTrack({{"type", "midi"}, {"name", "Bass"}});
	const uint64_t vox = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	const uint64_t lead = window.addTrack({{"type", "instrument"}, {"name", "Lead"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 4; }));
	window.list.select({keys, bass, vox});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	// A track's channel in the project window's copy of the project, which the inspector shows. The copy follows the
	// engine late: an answer asked for before a choice may arrive after it and show the old input again until the
	// choice's own change arrives. Waiting on the engine alone, the list could show "all" after the undo only because
	// the choice hadn't arrived yet; picking Chord Pads while the list then showed it again changed nothing (#2228).
	const auto shown = [&](uint64_t track)
	{
		const Json& project = window.display.project();
		for (const Json& each : project.at("tracks"))
			if (each.at("id") == track)
				for (const Json& channel : project.at("channels"))
					if (channel.at("id") == each.at("channel"))
						return channel;
		return Json(); // null: at() throws, which waitUntil waits out
	};
	// Chord Pads, the list's second choice, clicked holding the modifiers.
	const auto chooseChordPads = [&](const std::vector<std::string>& modifiers)
	{
		REQUIRE(window.shows(".inspector select[control=input]", "all"));
		window.click(".inspector select[control=input]");
		// RmlUi lays an open list out when it draws it, and the shell doesn't draw a hidden window on every step
		// everywhere (Linux CI): a screenshot draws it.
		window.app.screenshot("inspector-input-list-open", {200, 200});
		Rml::Element* option = nullptr;
		Rml::Context& context = window.app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (auto* select = dynamic_cast<Rml::ElementFormControlSelect*>(
					context.GetDocument(i)->QuerySelector(".inspector select[control=input]")))
				option = select->GetOption(1);
		REQUIRE(option != nullptr);
		const Rml::Vector2f at =
			option->GetAbsoluteOffset(Rml::BoxArea::Border) + (option->GetBox().GetSize(Rml::BoxArea::Border) / 2.0F);
		window.app.ui().click(std::nullopt,
			{"", 0, ui::Point{static_cast<int>(std::lround(at.x)), static_cast<int>(std::lround(at.y))}},
			ui::MouseButton::Left, 1, modifiers);
		window.app.shell().step(std::chrono::milliseconds(0));
	};
	// Without them, only the track the inspector shows.
	chooseChordPads({});
	REQUIRE(window.app.waitUntil([&] { return shown(keys).at("midiInput") == "chordPads"; }));
	CHECK(window.channel(bass).at("midiInput") == "all");
	window.call("history.undo");
	const int64_t position = window.historyPosition();
	chooseChordPads({"shift", "alt"});
	REQUIRE(window.app.waitUntil([&] { return shown(bass).at("midiInput") == "chordPads"; }));
	CHECK(window.channel(keys).at("midiInput") == "chordPads");
	CHECK(window.channel(lead).at("midiInput") == "all");
	CHECK(window.historyPosition() == position + 1);
	window.call("history.undo");
	CHECK(window.channel(keys).at("midiInput") == "all");
	CHECK(window.channel(bass).at("midiInput") == "all");

	// The same from the keyboard: Down in the open list, with and without the modifiers.
	const auto downToChordPads = [&](const std::string& keyName)
	{
		REQUIRE(window.shows(".inspector select[control=input]", "all"));
		window.click(".inspector select[control=input]");
		window.app.ui().key(std::nullopt, keyName);
		window.click(".inspector select[control=input]");
	};
	downToChordPads("Down");
	REQUIRE(window.app.waitUntil([&] { return shown(keys).at("midiInput") == "chordPads"; }));
	CHECK(window.channel(bass).at("midiInput") == "all");
	window.call("history.undo");
	downToChordPads("Shift+Alt+Down");
	REQUIRE(window.app.waitUntil([&] { return shown(bass).at("midiInput") == "chordPads"; }));
	CHECK(window.channel(keys).at("midiInput") == "chordPads");
	CHECK(window.channel(lead).at("midiInput") == "all");
	CHECK(window.historyPosition() == position + 1);
	window.call("history.undo");
	CHECK(window.channel(keys).at("midiInput") == "all");
	CHECK(window.channel(bass).at("midiInput") == "all");
}

TEST_CASE("the inspector's MIDI Inserts and MIDI Sends sections show and change the track's MIDI effects", "[ui]")
{
	Window window;
	const uint64_t keys = window.addTrack({{"type", "instrument"}, {"name", "Keys"}});
	const uint64_t bass = window.addTrack({{"type", "instrument"}, {"name", "Bass"}});
	const uint64_t vox = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	const uint64_t marker = window.addTrack({{"type", "marker"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 4; }));
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	CHECK_FALSE(hasClass(window.app, ".inspector [section=midiInserts]", "unavailable"));
	CHECK_FALSE(hasClass(window.app, ".inspector [section=midiSends]", "unavailable"));
	// The sections above them closed, so that their controls are in view.
	for (const char* section : {"basics", "routing", "modifiers"})
		window.click(".inspector [section=" + std::string(section) + "] .section-header");
	const auto inserts = [&] { return window.channel(keys).at("midiInserts"); };
	const auto sends = [&] { return window.channel(keys).at("midiSends"); };
	const auto choose = [&](const std::string& select, int downs)
	{
		window.click(select);
		for (int i = 0; i < downs; ++i)
			window.app.ui().key(std::nullopt, "Down");
		window.click(select);
	};

	// An effect chosen is on and its control panel opens (p. 1105): the chord generator, after No Effect and the
	// arpeggiator.
	choose(".inspector select[control=midiInserts-0-effect]", 2);
	REQUIRE(window.app.waitUntil([&] { return inserts().at("slots")[0].at("effect") == "chordGenerator"; }));
	const std::string first = ".inspector [section=midiInserts] .midi-effect-slot[slot=0]";
	CHECK(hasClass(window.app, first, "open"));
	REQUIRE(window.app.waitUntil(
		[&] { return !elements(window.app, ".inspector select[control=midiInserts-0-parameter-chord]").empty(); }));
	choose(".inspector select[control=midiInserts-0-parameter-chord]", 1);
	REQUIRE(window.app.waitUntil([&] { return inserts().at("slots")[0].at("parameters").at("chord") == 1; }));
	window.click(".inspector button[control=midiInserts-0-on]");
	REQUIRE(window.app.waitUntil([&] { return inserts().at("slots")[0].at("on") == false; }));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, first, "off"); }));
	window.click(".inspector button[control=midiInserts-bypass]");
	REQUIRE(window.app.waitUntil([&] { return inserts().at("bypass") == true; }));
	// The divider below the first slot: that insert is recorded.
	choose(".inspector select[control=midiInserts-divider]", 1);
	REQUIRE(window.app.waitUntil([&] { return inserts().at("divider") == 1; }));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, first, "recorded"); }));
	// Dragged below the third slot, the divider goes there in one step (p. 1105).
	const int64_t beforeDrag = window.historyPosition();
	CHECK(hasClass(window.app, ".inspector .midi-divider[gap=1]", "at"));
	window.app.ui().drag(std::nullopt, {".inspector .midi-divider[gap=1]", 0, std::nullopt},
		{".inspector .midi-divider[gap=3]", 0, std::nullopt});
	REQUIRE(window.app.waitUntil([&] { return inserts().at("divider") == 3; }));
	CHECK(window.historyPosition() == beforeDrag + 1);
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, ".inspector .midi-divider[gap=3]", "at"); }));
	CHECK_FALSE(hasClass(window.app, ".inspector .midi-divider[gap=1]", "at"));
	REQUIRE(window.app.waitUntil([&]
		{ return hasClass(window.app, ".inspector [section=midiInserts] .midi-effect-slot[slot=2]", "recorded"); }));
	// When the inspector shows another track during a drag, the drag ends without moving a divider, neither the
	// dragged track's nor the one shown at its end.
	const ui::Target gap2 = {".inspector .midi-divider[gap=2]", 0, std::nullopt};
	window.app.ui().press(std::nullopt, {".inspector .midi-divider[gap=3]", 0, std::nullopt}, ui::MouseButton::Left);
	window.app.ui().move(std::nullopt, gap2);
	window.list.select({bass});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Bass"));
	window.app.ui().release(std::nullopt, gap2, ui::MouseButton::Left);
	CHECK(hasClass(window.app, ".inspector .midi-divider[gap=0]", "at"));
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	CHECK(window.historyPosition() == beforeDrag + 1);
	CHECK(window.channel(bass).at("midiInserts").at("divider") == 0);
	CHECK(inserts().at("divider") == 3);
	CHECK(hasClass(window.app, ".inspector .midi-divider[gap=3]", "at"));
	// Nor when it shows a track without a channel, a marker track, released where the mouse is.
	window.app.ui().press(std::nullopt, {".inspector .midi-divider[gap=3]", 0, std::nullopt}, ui::MouseButton::Left);
	window.app.ui().move(std::nullopt, gap2);
	window.list.select({marker});
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, ".inspector [section=basics]", "unavailable"); }));
	window.app.ui().release(std::nullopt, {}, ui::MouseButton::Left);
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	CHECK(window.historyPosition() == beforeDrag + 1);
	CHECK(inserts().at("divider") == 3);
	CHECK(hasClass(window.app, ".inspector .midi-divider[gap=3]", "at"));
	// The edit button closes the control panel.
	window.click(first + " .midi-effect-edit");
	CHECK_FALSE(hasClass(window.app, first, "open"));
	window.click(".inspector [section=midiInserts] .section-header");

	// A send: the arpeggiator with its gate, to the other instrument track, before the modifiers and inserts.
	choose(".inspector select[control=midiSends-0-effect]", 1);
	REQUIRE(window.app.waitUntil([&] { return sends().at("slots")[0].at("effect") == "arpeggiator"; }));
	REQUIRE(window.app.waitUntil(
		[&] { return !elements(window.app, ".inspector valuefield[control=midiSends-0-parameter-gate]").empty(); }));
	window.type(".inspector valuefield[control=midiSends-0-parameter-gate]", "75");
	REQUIRE(window.app.waitUntil([&] { return sends().at("slots")[0].at("parameters").at("gate") == 75.0; }));
	choose(".inspector select[control=midiSends-0-output]", 1);
	REQUIRE(window.app.waitUntil([&] { return sends().at("slots")[0].at("output") == window.channel(bass).at("id"); }));
	const uint64_t rack = window.addTrack({{"type", "rackInstrument"}, {"name", "Return"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 5; }));
	choose(".inspector select[control=midiSends-0-output]", 1);
	REQUIRE(window.app.waitUntil([&] { return sends().at("slots")[0].at("output") == window.channel(rack).at("id"); }));
	window.click(".inspector button[control=midiSends-pre]");
	REQUIRE(window.app.waitUntil([&] { return sends().at("pre") == true; }));

	// Changes from another client show, and undo restores them.
	window.call("channel.set",
		{{"channel", window.channel(keys).at("id")}, {"midiSends", {{"slots", {{{"parameters", {{"gate", 20}}}}}}}}});
	CHECK(window.shows(".inspector valuefield[control=midiSends-0-parameter-gate]", "20"));
	window.call("history.undo");
	CHECK(window.shows(".inspector valuefield[control=midiSends-0-parameter-gate]", "75"));
	// An output set through the engine API can be a port, including one that isn't connected here.
	window.call("channel.set",
		{{"channel", window.channel(keys).at("id")}, {"midiSends", {{"slots", {{{"output", "dummy/out/Send"}}}}}}});
	REQUIRE(window.shows(".inspector select[control=midiSends-0-output]", "dummy/out/Send"));
	choose(".inspector select[control=midiSends-0-output]", 0);
	CHECK(sends().at("slots")[0].at("output") == "dummy/out/Send");

	// Tracks without notes don't have them.
	window.list.select({vox});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	CHECK(hasClass(window.app, ".inspector [section=midiInserts]", "unavailable"));
	CHECK(hasClass(window.app, ".inspector [section=midiSends]", "unavailable"));
}

TEST_CASE("the inspector's Note Expression section shows and changes the track's input assignments, ranges and bypass",
	"[ui]")
{
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Keys");
	backend->addLoopback("Pads");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	Window window(1200, std::move(backends));
	const uint64_t keys = window.addTrack({{"type", "instrument"}, {"name", "Keys"}});
	const uint64_t voice = window.addTrack({{"type", "audio"}, {"name", "Voice"}});
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	CHECK_FALSE(hasClass(window.app, ".inspector [section=noteExpression]", "unavailable"));
	for (const char* section : {"basics", "routing", "modifiers", "midiInserts", "midiSends"})
		window.click(".inspector [section=" + std::string(section) + "] .section-header");
	const auto setup = [&] { return window.channel(keys).at("noteExpression"); };
	const std::string section = ".inspector [section=noteExpression] ";

	window.click(section + "button[control=noteExpression-bypass]");
	REQUIRE(window.app.waitUntil([&] { return setup().at("bypass") == true; }));
	// Tuning selected: its range in Parameter Details, its input from the list and its range typed.
	window.click(section + "[expression=\"2\"]");
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, section + "[expression=\"2\"]", "selected"); }));
	CHECK(attribute(window.app, section + "valuefield[control=noteExpression-max]", "max") == "120");
	CHECK(window.shows(section + "valuefield[control=noteExpression-min]", "-120.00"));
	window.click(section + "select[control=noteExpression-input]");
	window.app.ui().key(std::nullopt, "Down");
	window.click(section + "select[control=noteExpression-input]");
	window.type(section + "valuefield[control=noteExpression-max]", "12");
	const Json tuning = {{"type", "tuning"}, {"input", "pitchBend"}, {"min", -120.0}, {"max", 12.0}};
	REQUIRE(window.app.waitUntil([&] { return setup().at("inputs") == Json::array({tuning}); }));
	CHECK(element(window.app, section + "[expression=\"2\"] .expression-in").value("text", "") == "PB");

	// MIDI Learn on brightness takes the next controller the track receives: none from an input that isn't among
	// all MIDI inputs.
	std::string pads;
	const Json ports = window.call("midi.ports");
	for (const Json& port : ports.at("ports"))
		if (port.at("input") == true && port.at("name") == "Pads")
			pads = port.at("id").get<std::string>();
	REQUIRE(!pads.empty());
	window.call("midi.setPort", {{"id", pads}, {"input", true}, {"inAllInputs", false}});
	window.click(section + "[expression=\"5\"]");
	window.click(section + "button[control=noteExpression-learn]");
	const std::unique_ptr<midi::Output> keysOut = dummy.openOutput("Keys");
	const std::unique_ptr<midi::Output> padsOut = dummy.openOutput("Pads");
	// The device sends a controller, and the inspector hears of it (midi.activity, which offline the test runs).
	const auto send = [&](midi::Output& device, uint8_t number, uint8_t status = 0xB0)
	{
		audio::MidiMessage message;
		message.size = 3;
		message.bytes = {status, number, 64};
		device.send(message, hostTime() - 1000000000);
		return window.app.waitUntil(
			[&]
			{
				if (window.call("audio.get").at("running").get<bool>())
					return true; // the engine runs midi.activity itself
				window.call("audio.render", {{"frames", 128}});
				return !window.call("midi.activity").at("received").empty();
			});
	};
	REQUIRE(send(*padsOut, 22));
	for (int i = 0; i < 3; ++i)
		window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(setup().at("inputs").size() == 1);
	CHECK(hasClass(window.app, section + "button[control=noteExpression-learn]", "checked"));
	REQUIRE(send(*keysOut, 21));
	REQUIRE(window.app.waitUntil([&] { return setup().at("inputs").size() == 2; }));
	CHECK(setup().at("inputs").at(1) == Json{{"type", "brightness"}, {"input", "cc21"}, {"min", 0.0}, {"max", 1.0}});
	CHECK_FALSE(hasClass(window.app, section + "button[control=noteExpression-learn]", "checked"));

	// Learn ends when the inspector shows another track, so that the next controller goes to none.
	window.click(section + "button[control=noteExpression-learn]");
	REQUIRE(window.app.waitUntil(
		[&] { return hasClass(window.app, section + "button[control=noteExpression-learn]", "checked"); }));
	window.list.select({voice});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Voice"));
	window.list.select({keys});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	CHECK_FALSE(hasClass(window.app, section + "button[control=noteExpression-learn]", "checked"));
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return setup().at("inputs") == Json::array({tuning}); }));

	// With a single port as the track's MIDI input, Learn takes the controllers of that port only, also of one outside
	// all MIDI inputs (#641).
	window.call("channel.set", {{"channel", window.channel(keys).at("id")}, {"midiInput", "dummy/in/" + pads}});
	window.click(section + "button[control=noteExpression-learn]");
	REQUIRE(window.app.waitUntil(
		[&] { return hasClass(window.app, section + "button[control=noteExpression-learn]", "checked"); }));
	REQUIRE(send(*keysOut, 23));
	for (int i = 0; i < 3; ++i)
		window.app.shell().step(std::chrono::milliseconds(0));
	CHECK(setup().at("inputs").size() == 1);
	REQUIRE(send(*padsOut, 24));
	REQUIRE(window.app.waitUntil([&] { return setup().at("inputs").size() == 2; }));
	CHECK(setup().at("inputs").at(1).at("input") == "cc24");
	// A MIDI expression row learns poly pressure too, and shows its PP abbreviation in the In column.
	window.click(section + "[expression=\"9\"]");
	window.click(section + "button[control=noteExpression-learn]");
	REQUIRE(window.app.waitUntil(
		[&] { return hasClass(window.app, section + "button[control=noteExpression-learn]", "checked"); }));
	REQUIRE(send(*padsOut, 60, 0xA0));
	REQUIRE(window.app.waitUntil([&] { return setup().at("inputs").size() == 3; }));
	CHECK(setup().at("inputs").at(2).at("type") == "polyPressure");
	CHECK(setup().at("inputs").at(2).at("input") == "polyPressure");
	REQUIRE(window.app.waitUntil(
		[&] { return element(window.app, section + "[expression=\"9\"] .expression-in").value("text", "") == "PP"; }));
}

TEST_CASE("the inspector's Freeze Channel button freezes and unfreezes the shown track, lit while frozen", "[ui]")
{
	// Reference manual pp. 220, 991-993: Freeze Channel in the inspector freezes the active track only, whatever else
	// is selected (p. 220), opens the Freeze Channel Options dialog, and on a frozen track the Unfreeze Channel Options
	// dialog; the button lights up while the track is frozen.
	Window window;
	window.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const uint64_t synth = window.addTrack(
		{{"type", "instrument"}, {"instrument", "testSynth"}, {"name", "Synth"}, {"timeBase", "linear"}});
	const uint64_t part = window.addPart(synth, 0, 4800, "Part");
	window.call("note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", 100000}, {"pitch", 60}, {"velocity", 0.8}}}}});
	const uint64_t other = window.addTrack({{"type", "audio"}, {"name", "Other"}});
	const uint64_t midi = window.addTrack({{"type", "midi"}, {"name", "Keys"}});
	window.call(
		"channel.set", {{"channel", window.channel(midi).at("id")}, {"output", window.channel(synth).at("id")}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 3; }));
	const auto disabled = [&window](const char* control)
	{
		return element(window.app, std::string(".inspector button[control=") + control + "]")
			.at("attributes")
			.contains("disabled");
	};

	const std::string freeze = ".inspector button[control=freeze]";
	// Only audio and instrument tracks have the button.
	window.list.select({midi});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	CHECK(hasClass(window.app, freeze, "unavailable"));
	window.list.select({synth});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Synth"));
	CHECK(!hasClass(window.app, freeze, "unavailable"));
	CHECK(!hasClass(window.app, freeze, "checked"));
	CHECK(!disabled("record"));
	CHECK(!disabled("monitor"));

	// The track is frozen, as project.get tells it.
	const auto frozen = [&window](uint64_t track)
	{
		const Json project = window.call("project.get");
		for (const Json& each : project.at("tracks"))
			if (each.at("id") == track)
				return !each.at("frozen").is_null();
		return false;
	};
	const auto dialog = [&window](const char* id)
	{ return window.app.waitUntil([&] { return elements(window.app, id).size() == 1; }); };
	const std::chrono::seconds rendering(60);

	// With another track selected too, only the shown one freezes (p. 220).
	window.list.select({synth, other});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Synth"));
	window.click(freeze);
	REQUIRE(dialog("#freeze-options-dialog"));
	window.click("#freeze-options-ok");
	REQUIRE(window.app.waitUntil([&] { return frozen(synth); }, rendering));
	CHECK(!frozen(other));
	REQUIRE(window.app.waitUntil([&] { return hasClass(window.app, freeze, "checked"); }));
	// The freeze locks the shown track's monitor and record enable buttons.
	REQUIRE(window.app.waitUntil([&] { return disabled("record") && disabled("monitor"); }));
	// And its delay, which the freeze file has in it.
	const auto delayLocked = [&window]
	{ return element(window.app, ".inspector valuefield[control=delay]").at("attributes").contains("disabled"); };
	CHECK(delayLocked());
	// And those of the MIDI track that plays into it.
	window.list.select({midi});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	REQUIRE(window.app.waitUntil([&] { return disabled("record") && disabled("monitor"); }));
	window.click(".inspector button[control=record]");
	CHECK(window.channel(midi).at("recordEnable") == false);
	window.list.select({other});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Other"));
	CHECK(!disabled("record"));
	CHECK(!disabled("monitor"));
	CHECK(!delayLocked());
	window.list.select({synth});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Synth"));

	// On the frozen track, the Unfreeze Channel Options dialog opens; OK unfreezes it, and the button goes dark.
	window.click(freeze);
	REQUIRE(dialog("#unfreeze-options-dialog"));
	window.click("#unfreeze-options-ok");
	REQUIRE(window.app.waitUntil([&] { return !frozen(synth); }, rendering));
	REQUIRE(window.app.waitUntil([&] { return !hasClass(window.app, freeze, "checked"); }));
	REQUIRE(window.app.waitUntil([&] { return !disabled("record") && !disabled("monitor"); }));
	window.list.select({midi});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Keys"));
	REQUIRE(window.app.waitUntil([&] { return !disabled("record") && !disabled("monitor"); }));
}

TEST_CASE("dragging an insert in the inspector reorders the channel's slots, and with Alt copies one", "[ui]")
{
	Window window;
	const uint64_t audio = window.addTrack({{"type", "audio"}, {"name", "Vox"}});
	REQUIRE(window.app.waitUntil([&] { return window.display.project().at("tracks").size() == 1; }));
	window.list.select({audio});
	REQUIRE(window.shows(".inspector textdisplay.inspector-name", "Vox"));
	const Json channel = window.channel(audio).at("id");
	const auto insert = [&](const char* plugin)
	{ return window.call("plugin.insert", {{"channel", channel}, {"plugin", plugin}}).at("slot").at("id"); };
	const Json gain = insert("builtin:gainPan");
	const Json eq = insert("builtin:eq");
	const auto name = [](int slot)
	{ return ".inspector [section=inserts] .insert[slot=" + std::to_string(slot) + "] .insert-name"; };
	const auto shows = [&](int slot, const char* effect)
	{ return window.app.waitUntil([&] { return element(window.app, name(slot)).at("text") == effect; }); };
	REQUIRE(shows(1, "Parametric EQ"));
	const auto drag = [&](int from, int to, const std::vector<std::string>& modifiers = {})
	{
		window.app.ui().drag(std::nullopt, {name(from), 0, std::nullopt}, {name(to), 0, std::nullopt}, modifiers);
		window.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto slots = [&] { return window.channel(audio).at("slots"); };

	// Past the last effect it becomes the last one.
	drag(0, 3);
	REQUIRE(window.app.waitUntil([&] { return slots() == Json::array({eq, gain}); }));
	REQUIRE(shows(0, "Parametric EQ"));
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return slots() == Json::array({gain, eq}); }));
	REQUIRE(shows(1, "Parametric EQ"));

	drag(1, 0, {"Alt"});
	REQUIRE(window.app.waitUntil([&] { return slots().size() == 3; }));
	CHECK(slots().at(1) == gain);
	CHECK(slots().at(2) == eq);
	REQUIRE(shows(0, "Parametric EQ"));
	window.call("history.undo");
	REQUIRE(window.app.waitUntil([&] { return slots() == Json::array({gain, eq}); }));
}

TEST_CASE("the inspector's text comes from the string table in pseudo mode", "[ui]")
{
	test::UiApp app({1400, 1000}, true);
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.shell().step(std::chrono::milliseconds(0));
	const auto add = [&app](const char* type, const char* name)
	{ return app.call("track.add", {{"type", type}, {"name", name}}).at("track").at("id").get<uint64_t>(); };
	const uint64_t audio = add("audio", "Vox");
	const uint64_t midi = add("midi", "Keys");
	const uint64_t instrument = add("instrument", "Bass");
	const uint64_t chord = add("chord", "Chords");
	const uint64_t arranger = add("arranger", "Song");
	const uint64_t signature = add("signature", "Meter");
	const uint64_t effect = add("effect", "FX");
	const Json project = app.call("project.get");
	const auto channelOf = [&project](uint64_t track)
	{
		for (const Json& each : project.at("tracks"))
			if (each.at("id") == track)
				return each.at("channel").get<uint64_t>();
		return uint64_t{0};
	};
	const uint64_t audioChannel = channelOf(audio);
	// A 5.1 bus to send into, so that the surround panner's section shows too.
	const uint64_t room = app.call("bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("bus")
							  .at("id")
							  .get<uint64_t>();
	app.call("channel.set",
		{{"channel", audioChannel}, {"output", room},
			{"sends", {{{"send", 1}, {"destination", channelOf(effect)}, {"on", true}}}}});
	// A layered instrument and a track with two versions, so that their rows show.
	const Json layered = app.call("layered.create", {{"name", "Stack"}, {"source", midi}, {"layers", {instrument}}});
	const uint64_t stack = layered.at("folder").at("id").get<uint64_t>();
	app.call("trackVersion.add", {{"tracks", {audio}}});
	const auto audit = [&app](const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found[0].dump());
		CHECK(found[0].at("visible") == true);
		CHECK(test::translatedTree(found[0]));
	};
	const char* const sections[] = {"basics", "routing", "chords", "chordTrack", "arranger", "articulations",
		"trackVersions", "layers", "signature", "pre", "eq", "strip", "surround", "sends", "modifiers", "midiInserts",
		"midiSends", "noteExpression", "quickControls", "notepad"};
	// Set up Sections shows every section, and each one's header opens it.
	const auto showSections = [&]
	{
		// A right click in the inspector opens its Set up Sections pane: on a section's header, which has no menu of
		// its own, of one that the track shows.
		std::string opener;
		for (const char* section : sections)
		{
			const std::string one = std::string(".inspector [section=") + section + "]";
			if (!hasClass(app, one, "hidden") && element(app, one).at("visible") == true)
			{
				opener = one + " .section-header";
				break;
			}
		}
		REQUIRE(!opener.empty());
		app.ui().click(std::nullopt, {opener, 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.waitUntil([&] { return elements(app, "#inspector-setup [setup-all]").size() == 1; }));
		app.ui().click(std::nullopt, {"#inspector-setup [setup-all]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		app.ui().key(std::nullopt, "Escape");
		app.shell().step(std::chrono::milliseconds(1));
		for (const char* section : sections)
		{
			const std::string one = std::string(".inspector [section=") + section + "]";
			if (hasClass(app, one, "hidden") || !hasClass(app, one, "collapsed"))
				continue;
			app.ui().click(std::nullopt, {one + " .section-header", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
			REQUIRE(app.waitUntil([&] { return !hasClass(app, one, "collapsed"); }));
		}
	};

	// The track the inspector then shows, once its project has come.
	const auto select = [&app](uint64_t track, const char* name)
	{
		app.appUi().trackList()->select({track});
		REQUIRE(
			app.waitUntil([&] { return attribute(app, ".inspector textdisplay.inspector-name", "value") == name; }));
		app.shell().step(std::chrono::milliseconds(0));
	};

	// The audio track's sections: the channel strip's, the sends' and the panner's.
	select(audio, "Vox");
	showSections();
	app.shell().step(std::chrono::milliseconds(0));
	audit(".inspector");

	// The Chords section (pp. 1338-1340) shows for the audio track too, while the project has a chord track, with the
	// two modes an audio track may follow in: Off and Single Voice (#3300). The live input is a MIDI track's.
	{
		const std::string chords = ".inspector [section=chords]";
		CHECK(!hasClass(app, chords, "unavailable"));
		CHECK(element(app, chords).at("visible") == true);
		const Json follow = elements(app, chords + " select[control=followChords]");
		REQUIRE(follow.size() == 1);
		INFO(follow[0].dump());
		const Json options = follow[0].value("options", Json::array());
		REQUIRE(options.size() == 2);
		CHECK(options[0].value("text", std::string()) == app.appUi().strings().text("common.off"));
		CHECK(options[1].value("text", std::string()) == app.appUi().strings().text("inspector.singleVoice"));
		CHECK(element(app, chords + " [row=liveInput]").at("visible") == false);
	}

	// The sends' pop-up menu.
	app.ui().click(
		std::nullopt, {".inspector [section=sends] .audio-send", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&] { return hasClass(app, "#inspector-send-menu", "open"); }));
	audit("#inspector-send-menu");
	app.ui().key(std::nullopt, "Escape");
	app.shell().step(std::chrono::milliseconds(0));

	// A MIDI track's: the modifiers, the MIDI effects, the note expressions, the quick controls and the articulation
	// map, and their menus.
	select(midi, "Keys");
	REQUIRE(app.waitUntil([&] { return !hasClass(app, ".inspector [section=modifiers]", "unavailable"); }));
	showSections();
	app.shell().step(std::chrono::milliseconds(0));
	audit(".inspector");

	// The MIDI track follows the chord track in any mode: the whole list, and the live input's row too.
	{
		const std::string chords = ".inspector [section=chords]";
		const Json follow = elements(app, chords + " select[control=followChords]");
		REQUIRE(follow.size() == 1);
		INFO(follow[0].dump());
		CHECK(follow[0].value("options", Json::array()).size() == 7);
		CHECK(element(app, chords + " [row=liveInput]").at("visible") == true);
	}
	app.ui().click(
		std::nullopt, {".inspector .inspector-expression-functions", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return hasClass(app, "#inspector-expression-menu", "open"); }));
	audit("#inspector-expression-menu");
	app.ui().key(std::nullopt, "Escape");
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().click(
		std::nullopt, {".inspector .inspector-retrospective", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return hasClass(app, "#inspector-retrospective-menu", "open"); }));
	audit("#inspector-retrospective-menu");
	app.ui().key(std::nullopt, "Escape");
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().click(std::nullopt, {".inspector [section=quickControls] .section-header", 0, std::nullopt},
		ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&] { return hasClass(app, "#inspector-quickcontrols-menu", "open"); }));
	audit("#inspector-quickcontrols-menu");
	app.ui().key(std::nullopt, "Escape");
	app.shell().step(std::chrono::milliseconds(0));

	// The layered instrument's, the chord track's, the arranger track's and the signature track's own sections.
	for (const auto& [track, name] : {std::pair{stack, "Stack"}, std::pair{chord, "Chords"},
			 std::pair{arranger, "Song"}, std::pair{signature, "Meter"}})
	{
		select(track, name);
		showSections();
		app.shell().step(std::chrono::milliseconds(0));
		audit(".inspector");
	}
}

TEST_CASE("the inspector's lists take their text from the string table when they are built again", "[ui]")
{
	// The arranger chain's and the events' rows, the signature events', the layers' and the quick controls' Presets
	// and targets menus are built again as the project changes, after the document's own localize pass, so their
	// text comes from the table in C++: in pseudo mode a row's tooltip and a menu item's text are translated, and
	// neither is empty, which an unlocalized data-i18n attribute would leave behind (#52).
	test::UiApp app({1400, 1000}, true);
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.appUi().docking().open("inspector");
	app.shell().step(std::chrono::milliseconds(0));
	const auto add = [&app](const char* type, const char* name)
	{ return app.call("track.add", {{"type", type}, {"name", name}}).at("track").at("id").get<uint64_t>(); };
	const uint64_t arranger = add("arranger", "Song");
	const uint64_t verse = app.call("arranger.add", {{"position", 0}, {"end", 4 * g_quarter}, {"name", "Verse"}})
							   .at("event")
							   .at("id")
							   .get<uint64_t>();
	const uint64_t chorus =
		app.call("arranger.add", {{"position", 4 * g_quarter}, {"end", 8 * g_quarter}, {"name", "Chorus"}})
			.at("event")
			.at("id")
			.get<uint64_t>();
	app.call("arranger.setChain", {{"steps", {{{"event", verse}}, {{"event", chorus}}}}});
	app.call("arranger.setMode", {{"mode", true}});
	const uint64_t signature = add("signature", "Meter");
	app.call("signature.add", {{"bar", 4}, {"numerator", 3}, {"denominator", 4}});
	const uint64_t midi = add("midi", "Keys");
	const uint64_t instrument = add("instrument", "Bass");
	const uint64_t stack = app.call("layered.create", {{"name", "Stack"}, {"source", midi}, {"layers", {instrument}}})
							   .at("folder")
							   .at("id")
							   .get<uint64_t>();
	const auto select = [&app](uint64_t track, const char* name)
	{
		app.appUi().trackList()->select({track});
		REQUIRE(
			app.waitUntil([&] { return attribute(app, ".inspector textdisplay.inspector-name", "value") == name; }));
		app.shell().step(std::chrono::milliseconds(0));
	};
	// A text or an attribute of an element the inspector built again: not empty, and from the table.
	const auto audited = [&app](const std::string& selector, const std::string& name)
	{
		const Json found = elements(app, selector);
		REQUIRE(!found.empty());
		for (const Json& each : found)
		{
			const std::string value = name == "text"
				? each.value("text", std::string())
				: each.value("attributes", Json::object()).value(name, std::string());
			INFO(selector << " " << name << ": " << value);
			CHECK(!value.empty());
			CHECK(test::translated(value));
		}
	};

	// The arranger's two events and its chain's two steps: a row's trigger, its go to step, its repeats and its
	// repeat mode.
	select(arranger, "Song");
	REQUIRE(
		app.waitUntil([&] { return elements(app, ".inspector [section=arranger] .arranger-trigger").size() == 2; }));
	audited(".inspector [section=arranger] .arranger-trigger", "title");
	audited(".inspector [section=arranger] .arranger-locate", "title");
	audited(".inspector [section=arranger] .repeats", "title");
	audited(".inspector [section=arranger] select.mode", "title");
	// The repeat modes' entries, which come from the arranger editor's own ids; the rows' names are the user's, so
	// the rows are marked as data and their entries are checked here.
	const Json modeSelects = elements(app, ".inspector [section=arranger] select.mode");
	REQUIRE(modeSelects.size() == 2);
	const Json modes = modeSelects[0].value("options", Json::array());
	REQUIRE(modes.size() == 3);
	for (const Json& option : modes)
	{
		const std::string value = option.value("text", std::string());
		INFO("repeat mode: " << option.dump());
		CHECK(!value.empty());
		CHECK(test::translated(value));
	}

	// The signature events' click pattern buttons, and the layered instrument's Delete on a layer, with its text.
	select(signature, "Meter");
	REQUIRE(app.waitUntil(
		[&] { return elements(app, ".inspector [section=signature] .signature-event-pattern").size() == 2; }));
	audited(".inspector [section=signature] .signature-event-pattern", "title");
	select(stack, "Stack");
	REQUIRE(app.waitUntil(
		[&] { return elements(app, ".inspector [section=layers] .inspector-layer-remove").size() == 1; }));
	audited(".inspector [section=layers] .inspector-layer-remove", "title");
	audited(".inspector [section=layers] .inspector-layer-remove", "text");

	// The quick controls' Presets submenu, and the targets menu's No Parameter and Mixer folder.
	select(midi, "Keys");
	app.ui().click(std::nullopt, {".inspector [section=quickControls] .section-header", 0, std::nullopt},
		ui::MouseButton::Right, 1, {});
	REQUIRE(app.waitUntil([&] { return hasClass(app, "#inspector-quickcontrols-menu", "open"); }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, "#inspector-quickcontrols-menu .quickcontrols-presets .quickcontrols-save-preset")
					   .size() == 1;
		}));
	audited("#inspector-quickcontrols-menu .quickcontrols-presets .quickcontrols-save-preset", "text");
	app.ui().key(std::nullopt, "Escape");
	app.shell().step(std::chrono::milliseconds(0));
	const std::string slot = ".inspector [section=quickControls] select[control=quickControl-0]";
	REQUIRE(app.waitUntil([&] { return elements(app, slot).size() == 1; }));
	app.ui().click(std::nullopt, {slot, 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.waitUntil([&] { return hasClass(app, "#inspector-quickcontrols-targets", "open"); }));
	audited("#inspector-quickcontrols-targets .qc-no-parameter", "text");
	// The Mixer folder's label, in the menu's own text: the parameter and track names around it are the engine's and
	// the user's, marked as data.
	{
		const Json menu = elements(app, "#inspector-quickcontrols-targets");
		REQUIRE(menu.size() == 1);
		const std::string text = menu[0].value("text", std::string());
		const std::string mixer = app.appUi().strings().text("mixer.title");
		INFO(menu[0].dump());
		CHECK(!mixer.empty());
		CHECK(text.find(mixer) != std::string::npos);
	}
}
