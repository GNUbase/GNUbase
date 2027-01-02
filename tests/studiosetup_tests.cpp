// SPDX-License-Identifier: GPL-3.0-or-later
// The studio setup dialog (#79, docs/features/studio-setup.md) in the app's UI, on the dummy device and a dummy MIDI
// port, driven with ui::Automation as MCP's UI tools drive it: what it shows comes from the engine, and what the user
// changes in it reaches the engine.
#include "uiapp.h"

#include "platform/audio/dummydevice.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/ElementUtilities.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase;
using Catch::Matchers::ContainsSubstring;
using engine::Json;

namespace
{
	// A dummy MIDI backend with a keyboard plugged in: its input and output Keys.
	std::vector<std::unique_ptr<midi::Backend>> keyboard()
	{
		auto backend = std::make_unique<midi::DummyBackend>();
		backend->addLoopback("Keys");
		std::vector<std::unique_ptr<midi::Backend>> backends;
		backends.push_back(std::move(backend));
		return backends;
	}

	// Two keyboards: Keys and Pads.
	std::vector<std::unique_ptr<midi::Backend>> keyboards()
	{
		auto backend = std::make_unique<midi::DummyBackend>();
		backend->addLoopback("Keys");
		backend->addLoopback("Pads");
		std::vector<std::unique_ptr<midi::Backend>> backends;
		backends.push_back(std::move(backend));
		return backends;
	}

	// Stands in for Windows MIDI Services, with the keyboard under another name.
	class Services : public midi::DummyBackend
	{
	public:
		std::string name() const override { return "services"; }
		std::string replaces() const override { return "dummy"; }
	};

	// An audio interface without hardware, fake-1: it runs like the dummy device and lists two clock sources, none of
	// them current, as some ASIO drivers report them.
	audio::DeviceInfo fakeInfo()
	{
		audio::DeviceInfo info;
		info.id = "fake-1";
		info.name = "Fake interface";
		info.inputs = {"In 1", "In 2"};
		info.outputs = {"Out 1", "Out 2"};
		info.sampleRates = {48000.0};
		info.blockSizes = {256};
		info.clockSources = {"Internal", "Word clock"};
		return info;
	}

	class FakeDevice : public audio::DummyDevice
	{
	public:
		explicit FakeDevice(std::string missingInput = {})
			: DummyDevice(audio::DeviceFormat{}, 0), m_missingInput(std::move(missingInput))
		{
		}
		audio::DeviceInfo info() const override { return fakeInfo(); }
		std::string missingInputReason() const override { return m_missingInput; }

	private:
		std::string m_missingInput;
	};

	class FakeBackend : public audio::Backend
	{
	public:
		explicit FakeBackend(std::string missingInput = {}, std::string name = "fake")
			: m_missingInput(std::move(missingInput)), m_name(std::move(name))
		{
		}

		std::string name() const override { return m_name; }
		std::vector<audio::DeviceInfo> devices() override { return {fakeInfo()}; }

		std::unique_ptr<audio::Device> open(const audio::DeviceConfig& config) override
		{
			if (!config.device.empty() && config.device != "fake-1")
				throw audio::DeviceError("no device " + config.device);
			return std::make_unique<FakeDevice>(m_missingInput);
		}

	private:
		std::string m_missingInput; // why its device has no inputs
		std::string m_name;
	};

	// The fake interface's driver before the dummy device's.
	std::vector<std::unique_ptr<audio::Backend>> fakeInterface(const std::string& missingInput = {})
	{
		std::vector<std::unique_ptr<audio::Backend>> backends;
		backends.push_back(std::make_unique<FakeBackend>(missingInput));
		backends.push_back(std::make_unique<audio::DummyBackend>());
		return backends;
	}

	// The parameters the engine last ran the command with, or null if it didn't.
	Json lastRun(test::UiApp& app, const std::string& command)
	{
		Json parameters;
		const Json log = app.call("engine.commandLog");
		for (const Json& entry : log.at("commands"))
			if (entry.at("command") == command)
				parameters = entry.at("parameters");
		return parameters;
	}

	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	Json element(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		INFO(selector);
		REQUIRE(found.size() == 1);
		return found[0];
	}

	void click(test::UiApp& app, const std::string& selector, int index = 0)
	{
		app.ui().click(std::nullopt, {selector, index, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Replaces the text of a text field.
	void type(test::UiApp& app, const std::string& selector, int index, const std::string& text)
	{
		click(app, selector, index);
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
	}

	// Opens a drop-down list, picks the option that many above the selected one with the arrow key (below it if
	// negative), and closes it.
	void choose(test::UiApp& app, const std::string& select, int up)
	{
		click(app, select);
		for (int i = 0; i < std::abs(up); ++i)
			app.ui().key(std::nullopt, up > 0 ? "Up" : "Down");
		click(app, select);
	}

	// The text of the dialog's drop-down list's selected option.
	std::string selected(test::UiApp& app, const std::string& id)
	{
		return test::selectedOption(app, "#" + id);
	}

	// Picks the option with this text in the dialog's drop-down list.
	void pick(test::UiApp& app, const std::string& id, const std::string& text)
	{
		const Json options = test::selectOptions(app, "#" + id);
		int from = -1;
		int to = -1;
		for (int index = 0; index < static_cast<int>(options.size()); ++index)
		{
			if (options[static_cast<size_t>(index)].at("selected") == true)
				from = index;
			if (options[static_cast<size_t>(index)].at("text") == text)
				to = index;
		}
		INFO(id << " has " << options.dump());
		REQUIRE(from >= 0);
		REQUIRE(to >= 0);
		choose(app, "#" + id, from - to);
		CHECK(selected(app, id) == text);
	}

	// The texts of the cells of a row of the Generic Remote page's table.
	std::vector<std::string> cells(test::UiApp& app, const std::string& table, int control)
	{
		std::vector<std::string> texts;
		for (const Json& cell : elements(app, "#" + table + " tr[control=\"" + std::to_string(control) + "\"] td"))
			texts.push_back(cell.value("text", std::string()));
		return texts;
	}

	bool open(test::UiApp& app)
	{
		return !elements(app, "#studio-setup").empty();
	}

	// Opens the dialog through its UI command, as the main menu does.
	void openDialog(test::UiApp& app)
	{
		app.keys().run("dialog.studioSetup", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return open(app); }));
		app.shell().step(std::chrono::milliseconds(0));
	}

	bool closed(test::UiApp& app)
	{
		return app.waitUntil([&app] { return !open(app); });
	}

	// The MIDI port, or null.
	Json port(const Json& ports, const std::string& id, bool input)
	{
		for (const Json& entry : ports.at("ports"))
			if (entry.at("id") == id && entry.at("input") == input)
				return entry;
		return nullptr;
	}
}

TEST_CASE("the studio setup dialog shows the audio and MIDI devices and changes them through the engine", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	app.call("audio.setDevice", {{"outputChannels", 4}});
	openDialog(app);

	// The audio system page: the dummy device's driver, picked in the drivers of every backend.
	CHECK(element(app, "#page-system").at("visible") == true);
	CHECK(selected(app, "driver") == "dummy - Dummy device");
	CHECK(element(app, "#devices-device").at("text") == "Dummy device");

	// The device page: its settings and its ports.
	click(app, "#devices-device");
	CHECK(element(app, "#page-system").at("visible") == false);
	CHECK(element(app, "#page-device").at("visible") == true);
	CHECK(element(app, "#sample-rate").at("value") == "48000");
	CHECK(element(app, "#block-size").at("value") == "256");
	CHECK(element(app, "#control-panel").at("attributes").contains("disabled")); // the dummy driver has none
	CHECK(elements(app, "#audio-ports tr").size() == 6);
	CHECK(!element(app, "#externally-clocked").at("attributes").contains("checked"));
	choose(app, "#sample-rate", 1); // 44100, before 48000
	click(app, "#externally-clocked");
	type(app, "#audio-ports input.show-as", 0, "Mic");
	click(app, "#audio-ports input.visible", 5); // hides Output 4

	// The MIDI page: the keyboard's input and output.
	click(app, "#devices-midi");
	REQUIRE(elements(app, "#midi-ports tr").size() == 2);
	type(app, "#midi-ports input.show-as", 0, "My keys");
	click(app, "#midi-ports input.all-inputs");

	click(app, "#ok");
	CHECK(closed(app));
	const Json device = app.call("audio.get").at("device");
	CHECK(device.at("sampleRate") == 44100.0);
	CHECK(device.at("externallyClocked") == true);
	CHECK(device.at("outputChannels") == 4); // audio.set keeps the dummy device's own settings
	const Json ports = app.call("audio.ports");
	CHECK(ports.at("inputs")[0].at("showAs") == "Mic");
	CHECK(ports.at("inputs")[1].at("showAs") == "Input 2");
	CHECK(ports.at("outputs")[3].at("visible") == false);
	CHECK(ports.at("outputs")[2].at("visible") == true);
	const Json midiPorts = app.call("midi.ports");
	CHECK(port(midiPorts, "Keys", true).at("showAs") == "My keys");
	CHECK(port(midiPorts, "Keys", true).at("inAllInputs") == false);
	CHECK(port(midiPorts, "Keys", false).at("showAs") == "Keys");

	// It opens again with what the engine has now.
	openDialog(app);
	click(app, "#devices-device");
	CHECK(element(app, "#sample-rate").at("value") == "44100");
	CHECK(element(app, "#externally-clocked").at("attributes").contains("checked"));
	CHECK(elements(app, "#audio-ports input.show-as")[0].at("value") == "Mic");

	// The ports' Reset shows the system names and every port again, and OK sends them.
	click(app, "#reset-audio-ports");
	click(app, "#ok");
	CHECK(closed(app));
	CHECK(app.call("audio.ports").at("inputs")[0].at("showAs") == "Input 1");
	CHECK(app.call("audio.ports").at("outputs")[3].at("visible") == true);
}

TEST_CASE("the studio setup dialog's Video Player page changes the video settings through the engine", "[ui]")
{
	test::UiApp app({900, 640});
	openDialog(app);
	click(app, "#devices-video");
	CHECK(element(app, "#page-video").at("visible") == true);
	CHECK_THAT(element(app, "#page-video").at("text").get<std::string>(), ContainsSubstring("Onscreen Window"));
	CHECK_THAT(element(app, "#page-video").at("text").get<std::string>(), ContainsSubstring("Offset (ms)"));
	CHECK(element(app, "#video-color-space").at("value") == "auto");
	CHECK(element(app, "#video-offset").at("value") == "0");
	CHECK(element(app, "#video-active").at("attributes").contains("checked"));
	CHECK(element(app, "#video-active").at("attributes").contains("disabled"));
	CHECK(!element(app, "#video-show-timecode").at("attributes").contains("checked"));
	CHECK(element(app, "#video-timecode-position").at("value") == "bottomRight");
	CHECK(element(app, "#video-files-color-space").at("value") == "auto");

	// A bad offset is an error and sends no offset; the other changes apply.
	type(app, "#video-offset", 0, "20000");
	pick(app, "video-color-space", "P3D65 / Display P3");
	click(app, "#apply");
	CHECK_THAT(element(app, "#studio-setup-message").at("text").get<std::string>(), ContainsSubstring("Offset"));
	CHECK(app.call("video.get").at("offsetMs") == 0.0);
	CHECK(app.call("video.get").at("colorSpace") == "p3d65");
	CHECK(element(app, "#video-offset").at("value") == "0");

	// Cancel drops what changed.
	pick(app, "video-files-color-space", "sRGB");
	click(app, "#cancel");
	CHECK(closed(app));
	CHECK(app.call("video.get").at("filesColorSpace") == "auto");

	// OK sends every changed setting.
	openDialog(app);
	click(app, "#devices-video");
	pick(app, "video-color-space", "sRGB");
	type(app, "#video-offset", 0, "-12.5");
	click(app, "#video-show-timecode");
	pick(app, "video-timecode-position", "Top Left");
	pick(app, "video-files-color-space", "No Color Space");
	click(app, "#ok");
	CHECK(closed(app));
	const Json settings = app.call("video.get");
	CHECK(settings.at("colorSpace") == "srgb");
	CHECK(settings.at("offsetMs") == -12.5);
	CHECK(settings.at("showTimecode") == true);
	CHECK(settings.at("timecodePosition") == "topLeft");
	CHECK(settings.at("filesColorSpace") == "none");
}

TEST_CASE("the studio setup dialog switches Windows MIDI Services on and shows which backend is in use", "[ui]")
{
	{
		test::UiApp plain({900, 640}, keyboard());
		openDialog(plain);
		click(plain, "#devices-midi");
		CHECK(elements(plain, "#windows-midi-services").empty()); // no backend here has the choice
	}
	auto services = std::make_unique<Services>();
	services->addLoopback("New keys", true);
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(services));
	backends.push_back(std::move(keyboard().front()));
	test::UiApp app({900, 640}, std::move(backends));
	openDialog(app);
	click(app, "#devices-midi");
	CHECK(!element(app, "#windows-midi-services").at("attributes").contains("checked"));
	CHECK(element(app, "#midi-services-status").at("text") == "WinMM is in use");
	CHECK(port(app.call("midi.ports"), "Keys", true).at("present") == true);
	click(app, "#windows-midi-services");
	click(app, "#apply");
	CHECK(element(app, "#windows-midi-services").at("attributes").contains("checked"));
	CHECK(element(app, "#midi-services-status").at("text") == "Windows MIDI Services is in use");
	const Json ports = app.call("midi.ports");
	CHECK(port(ports, "Keys", true).at("present") == false);
	CHECK(port(ports, "New keys", true).at("open") == true);
}

TEST_CASE("the studio setup dialog's Note Expression Input page sets up a MIDI input's MPE input", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	openDialog(app);
	click(app, "#devices-mpe");
	CHECK(element(app, "#page-mpe").at("visible") == true);
	CHECK(element(app, "#page-midi").at("visible") == false);
	// The MIDI inputs, the keyboard's: no MPE input yet. First Channel is only for channel rotation.
	CHECK(selected(app, "mpe-input") == "Keys");
	const std::string fields = ".mpe-port.shown ";
	CHECK(element(app, fields + "select.mpe-mode").at("value") == "off");
	CHECK(element(app, fields + "select.mpe-first-channel").at("attributes").contains("disabled"));
	choose(app, fields + "select.mpe-mode", -3); // Channel Rotation, below Off and the two zones
	CHECK_FALSE(element(app, fields + "select.mpe-first-channel").at("attributes").contains("disabled"));
	choose(app, fields + "select.mpe-first-channel", -1);
	click(app, fields + "input.mpe-tuning");
	choose(app, fields + "select.mpe-initial-y", -2); // Center (64)

	// A pitch range out of range keeps the dialog open with the message, and sends nothing.
	type(app, fields + "input.mpe-pitch-range", 0, "200");
	click(app, "#ok");
	CHECK(open(app));
	CHECK_THAT(element(app, "#studio-setup-message").at("text").get<std::string>(), ContainsSubstring("Pitch Range"));
	CHECK(port(app.call("midi.ports"), "Keys", true).at("mpe").at("mode") == "off");

	click(app, "#devices-mpe");
	type(app, fields + "input.mpe-pitch-range", 0, "24");
	choose(app, fields + "select.mpe-mode", -3);
	choose(app, fields + "select.mpe-first-channel", -1);
	click(app, fields + "input.mpe-tuning");
	choose(app, fields + "select.mpe-initial-y", -2);
	click(app, "#ok");
	CHECK(closed(app));
	CHECK(port(app.call("midi.ports"), "Keys", true).at("mpe") == Json::parse(R"({"mode": "rotation", "channels": 15,
		"upperChannels": 7, "firstChannel": 2, "pitchRange": 24, "tuning": false, "initialX": "off", "initialY": "center",
		"xMessage": "pitchBend", "pressureMessage": "aftertouch", "yMessage": "cc74", "xExpression": "none",
		"pressureExpression": "pressure", "yExpression": "brightness"})"));
}

TEST_CASE("the Note Expression Input page sets up both MPE zones, each with its member channels", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	openDialog(app);
	click(app, "#devices-mpe");
	// Upper Zone Channels is only for both zones (#1675).
	const std::string fields = ".mpe-port.shown ";
	CHECK(element(app, fields + "select.mpe-upper-channels").at("attributes").contains("disabled"));
	choose(app, fields + "select.mpe-mode", -4); // Both Zones, the last
	CHECK(element(app, fields + "select.mpe-mode").at("value") == "both");
	CHECK_FALSE(element(app, fields + "select.mpe-upper-channels").at("attributes").contains("disabled"));
	CHECK(element(app, fields + "select.mpe-first-channel").at("attributes").contains("disabled"));
	choose(app, fields + "select.mpe-upper-channels", -2); // 9, two below the 7 it starts with
	click(app, "#apply");
	// Used Channels is the lower zone's, which gets the rest of 14: the page shows it after Apply.
	const Json mpe = port(app.call("midi.ports"), "Keys", true).at("mpe");
	CHECK(mpe.at("mode") == "both");
	CHECK(mpe.at("upperChannels") == 9);
	CHECK(mpe.at("channels") == 5);
	CHECK(element(app, fields + "select.mpe-channels").at("value") == "5");
	CHECK(element(app, fields + "select.mpe-upper-channels").at("value") == "9");
	choose(app, fields + "select.mpe-mode", 1); // Channel Rotation
	CHECK(element(app, fields + "select.mpe-upper-channels").at("attributes").contains("disabled"));
	CHECK_FALSE(element(app, fields + "select.mpe-first-channel").at("attributes").contains("disabled"));
}

TEST_CASE("the MIDI Port Setup page sets up the MPE zones of a MIDI output", "[ui]")
{
	test::UiApp app({1024, 600}, keyboards());
	openDialog(app);
	click(app, "#devices-midi");
	// The outputs only, each with its own fields.
	CHECK(test::selectOptions(app, "#mpe-output").size() == 2);
	pick(app, "mpe-output", "Keys");
	const std::string fields = ".mpe-output.shown ";
	const std::string mode = fields + "select.mpe-mode";
	const std::string channels = fields + "select.mpe-channels";
	const std::string upperChannels = fields + "select.mpe-upper-channels";
	const std::string range = fields + "input.mpe-pitch-range";
	const auto enabled = [&app](const std::string& selector)
	{ return !element(app, selector).at("attributes").contains("disabled"); };
	const auto output = [&app](const std::string& id)
	{ return port(app.call("midi.ports"), id, false).at("mpeOutput"); };
	CHECK(element(app, mode).at("value") == "off");
	CHECK(element(app, channels).at("value") == "15");
	CHECK(element(app, range).at("value") == "48");
	CHECK(!enabled(channels));
	CHECK(!enabled(upperChannels));
	CHECK(!enabled(range));

	choose(app, mode, -1); // MPE's lower zone
	CHECK(enabled(channels));
	CHECK(!enabled(upperChannels));
	CHECK(enabled(range));
	choose(app, channels, 3); // 12
	type(app, range, 0, "24");
	pick(app, "mpe-output", "Pads");
	CHECK(element(app, mode).at("value") == "off");
	choose(app, mode, -3); // both zones, the last
	CHECK(enabled(upperChannels));
	choose(app, upperChannels, -2);            // 9
	CHECK(output("Keys").at("mode") == "off"); // nothing is sent before Apply
	click(app, "#apply");

	// Each output has what its fields had, the lower zone of two the rest of 14, and Pads still shows.
	CHECK(output("Keys") == Json{{"mode", "lower"}, {"channels", 12}, {"upperChannels", 7}, {"pitchRange", 24}});
	CHECK(output("Pads") == Json{{"mode", "both"}, {"channels", 5}, {"upperChannels", 9}, {"pitchRange", 48}});
	CHECK(selected(app, "mpe-output") == "Pads");
	CHECK(element(app, channels).at("value") == "5");

	// A pitch range out of range is an error and sends nothing, but not that of zones that are turned off.
	type(app, range, 0, "97");
	click(app, "#apply");
	CHECK_THAT(element(app, "#studio-setup-message").at("text").get<std::string>(), ContainsSubstring("Pitch Range"));
	CHECK(output("Pads").at("pitchRange") == 48);
	type(app, range, 0, "97");
	choose(app, mode, 3);
	CHECK(!enabled(range));
	click(app, "#ok");
	CHECK(closed(app));
	CHECK(output("Pads") == Json{{"mode", "off"}, {"channels", 5}, {"upperChannels", 9}, {"pitchRange", 48}});
	CHECK(output("Keys").at("mode") == "lower");
}

TEST_CASE("the MIDI Port Setup page's MPE output fits in every theme and language", "[ui]")
{
	test::UiApp app({1024, 600}, keyboard());
	const std::filesystem::path strings = std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings";
	const ui::StringTable english(strings / "en.json");
	ui::StringTable german(strings / "en.json");
	german.translate(strings / "de.json");
	for (const char* theme : {"gnubase", "dark", "light"})
	{
		INFO(theme);
		app.call("settings.set", {{"key", "ui.theme"}, {"value", theme}});
		openDialog(app);
		click(app, "#devices-midi");
		choose(app, ".mpe-output.shown select.mpe-mode", -3); // scrolls it into view
		const auto x = [](const Json& found) { return found.at("box").at("x").get<double>(); };
		const auto width = [](const Json& found) { return found.at("box").at("width").get<double>(); };
		const Json page = element(app, "#page-midi");
		const Json labels = elements(app, ".mpe-outputs .label");
		const Json controls = elements(app, ".mpe-outputs select, .mpe-outputs input");
		REQUIRE(labels.size() == 5);
		REQUIRE(controls.size() == 5);
		for (size_t i = 0; i < labels.size(); ++i)
		{
			CHECK(x(labels[i]) + width(labels[i]) <= x(controls[i]));
			CHECK(x(controls[i]) + width(controls[i]) <= x(page) + width(page));
		}
		// Each text has room on one line. A list needs 24 dp for its arrow, 6 dp of padding and 2 dp of border beside
		// its text; the window is at a dp ratio of 1.
		Rml::Element* list = nullptr;
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments() && list == nullptr; ++i)
			list = context.GetDocument(i)->GetElementById("mpe-output");
		REQUIRE(list != nullptr);
		for (const ui::StringTable* table : std::vector<const ui::StringTable*>{&english, &german})
		{
			const auto textWidth = [list, table](const std::string& id)
			{
				INFO(table->text(id));
				CHECK(table->contains(id));
				return Rml::ElementUtilities::GetStringWidth(list, table->text(id));
			};
			for (const char* id : {"studioSetup.mpeOutput", "studioSetup.multiChannelOutputMode",
					 "studioSetup.memberChannels", "studioSetup.upperZoneChannels", "studioSetup.pitchRange"})
				CHECK(textWidth(id) <= width(labels[0]));
			for (const char* id :
				{"studioSetup.mpeOff", "studioSetup.mpeLower", "studioSetup.mpeUpper", "studioSetup.mpeBoth"})
				CHECK(textWidth(id) + 32 <= width(controls[1]));
		}
		click(app, "#cancel");
		REQUIRE(closed(app));
	}
}

TEST_CASE("the Note Expression Input page sets each dimension's MIDI Message and Note Expression Assignment", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	openDialog(app);
	click(app, "#devices-mpe");
	const std::string fields = ".mpe-port.shown ";
	CHECK(element(app, fields + "select.mpe-pressure-message").at("value") == "aftertouch");
	CHECK(element(app, fields + "select.mpe-y-message").at("value") == "cc74");
	// With Use for Tuning, X plays tuning: its assignment can't change.
	CHECK(element(app, fields + "select.mpe-x-expression").at("value") == "tuning");
	CHECK(element(app, fields + "select.mpe-x-expression").at("attributes").contains("disabled"));
	choose(app, fields + "select.mpe-pressure-message", -13); // CC 11, after Aftertouch, Pitchbend and CC 0 to 10
	CHECK(element(app, fields + "select.mpe-pressure-message").at("value") == "cc11");
	choose(app, fields + "select.mpe-y-expression", 5); // Volume, five above Brightness
	CHECK(element(app, fields + "select.mpe-y-expression").at("value") == "volume");
	choose(app, fields + "select.mpe-pressure-expression", -1); // MIDI PolyPressure, below Pressure (#1829)
	CHECK(element(app, fields + "select.mpe-pressure-expression").at("value") == "polyPressure");
	// Off, X plays none and can be another expression; Tuning turns it on again.
	click(app, fields + "input.mpe-tuning");
	CHECK(element(app, fields + "select.mpe-x-expression").at("value") == "none");
	CHECK_FALSE(element(app, fields + "select.mpe-x-expression").at("attributes").contains("disabled"));
	choose(app, fields + "select.mpe-x-expression", -2); // Pan, below None and Volume
	CHECK(element(app, fields + "select.mpe-x-expression").at("value") == "pan");
	click(app, "#apply");
	Json mpe = port(app.call("midi.ports"), "Keys", true).at("mpe");
	CHECK(mpe.at("pressureMessage") == "cc11");
	CHECK(mpe.at("yExpression") == "volume");
	CHECK(mpe.at("pressureExpression") == "polyPressure");
	CHECK(mpe.at("tuning") == false);
	CHECK(mpe.at("xExpression") == "pan");
	choose(app, fields + "select.mpe-x-expression", -1); // Tuning, below Pan
	CHECK(element(app, fields + "input.mpe-tuning").at("attributes").contains("checked"));
	CHECK(element(app, fields + "select.mpe-x-expression").at("attributes").contains("disabled"));
	click(app, "#ok");
	CHECK(closed(app));
	// X keeps Pan as its own assignment under Use for Tuning (#1749), which it plays again with Use for Tuning off.
	mpe = port(app.call("midi.ports"), "Keys", true).at("mpe");
	CHECK(mpe.at("tuning") == true);
	CHECK(mpe.at("xExpression") == "pan");
	openDialog(app);
	click(app, "#devices-mpe");
	CHECK(element(app, fields + "select.mpe-x-expression").at("value") == "tuning");
	click(app, fields + "input.mpe-tuning");
	CHECK(element(app, fields + "select.mpe-x-expression").at("value") == "pan");
	click(app, "#ok");
	CHECK(closed(app));
	mpe = port(app.call("midi.ports"), "Keys", true).at("mpe");
	CHECK(mpe.at("tuning") == false);
	CHECK(mpe.at("xExpression") == "pan");
}

TEST_CASE("a detected MPE device has a page, and the MIDI Activity display shows its input", "[ui]")
{
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Keys");
	backend->addLoopback("LinnStrument MIDI");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	test::UiApp app({900, 640}, std::move(backends));
	openDialog(app);
	// Its page, named after the device, is the Note Expression Input page with its input, with its preset.
	const Json item = element(app, ".devices-mpe-device");
	CHECK(item.at("text") == "LinnStrument");
	click(app, ".devices-mpe-device");
	CHECK(element(app, "#page-mpe").at("visible") == true);
	CHECK(selected(app, "mpe-input") == "LinnStrument MIDI");
	const std::string fields = ".mpe-port.shown ";
	CHECK(element(app, fields + ".mpe-device").at("text") == "LinnStrument");
	CHECK(element(app, fields + "select.mpe-mode").at("value") == "lower");

	// The device plays: its messages show, the newest last, as midi.activity announces them.
	const std::unique_ptr<midi::Output> device = dummy.openOutput("LinnStrument MIDI");
	for (const std::vector<uint8_t>& bytes :
		std::vector<std::vector<uint8_t>>{{0x91, 60, 100}, {0xE1, 0, 64}, {0xB1, 74, 30}})
	{
		audio::MidiMessage message;
		message.size = static_cast<uint8_t>(bytes.size());
		std::copy(bytes.begin(), bytes.end(), message.bytes.begin());
		device->send(message, hostTime() - 1000000000);
	}
	// Offline the engine doesn't run midi.activity itself.
	if (!app.call("audio.get").at("running").get<bool>())
	{
		app.call("audio.render", {{"frames", 128}});
		app.call("midi.activity");
	}
	const std::string activity = fields + ".mpe-activity";
	CHECK(app.waitUntil([&app, &activity] { return elements(app, activity + " .mpe-message").size() == 3; }));
	const Json lines = elements(app, activity + " .mpe-message");
	REQUIRE(lines.size() == 3);
	CHECK(lines[0].at("text") == "Ch 2 Note On 60 100");
	CHECK(lines[1].at("text") == "Ch 2 Pitchbend 8192");
	CHECK(lines[2].at("text") == "Ch 2 CC 74 30");
	// Another input's activity shows on its own fields.
	choose(app, "#mpe-input", 1);
	CHECK(selected(app, "mpe-input") == "Keys");
	CHECK(elements(app, activity + " .mpe-message").empty());

	// Closed, the page stops listening (midi.activityListen), but not for a client that listens too, as an MCP
	// session or a script may (#1832); once that stops, input is no activity (#1749).
	app.call("midi.activityListen", {{"on", true}});
	click(app, "#cancel");
	CHECK(closed(app));
	engine::Client watcher(app.engine(), "watcher");
	// Whether midi.activity announced input: offline the test runs it, as the engine doesn't.
	const auto announced = [&](uint8_t pitch)
	{
		audio::MidiMessage message;
		message.size = 3;
		message.bytes = {0x91, pitch, 100};
		device->send(message, hostTime() - 1000000000);
		if (!app.call("audio.get").at("running").get<bool>())
		{
			app.call("audio.render", {{"frames", 128}});
			app.call("midi.activity");
		}
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
		while (std::chrono::steady_clock::now() < deadline)
			if (const std::optional<engine::Message> next = watcher.wait(std::chrono::milliseconds(50)))
				if (const auto* event = std::get_if<engine::Event>(&*next);
					event != nullptr && event->name == "midi.activity")
					return true;
		return false;
	};
	CHECK(announced(62));
	app.call("midi.activityListen", {{"on", false}});
	CHECK_FALSE(announced(64));
}

TEST_CASE("the Note Expression Input page keeps each MIDI input's edits, and its input after Apply", "[ui]")
{
	test::UiApp app({900, 640}, keyboards());
	openDialog(app);
	click(app, "#devices-mpe");
	CHECK(selected(app, "mpe-input") == "Keys");
	const std::string fields = ".mpe-port.shown ";
	choose(app, fields + "select.mpe-mode", -1);     // MPE Mode, Lower Zone
	choose(app, fields + "select.mpe-channels", -1); // 16, one more than a zone has
	choose(app, "#mpe-input", -1);
	CHECK(selected(app, "mpe-input") == "Pads");
	CHECK(element(app, fields + "select.mpe-mode").at("value") == "off");
	choose(app, fields + "select.mpe-mode", -2); // MPE Mode, Upper Zone
	// Back on Keys, its edit is still there.
	choose(app, "#mpe-input", 1);
	CHECK(selected(app, "mpe-input") == "Keys");
	CHECK(element(app, fields + "select.mpe-mode").at("value") == "lower");
	choose(app, "#mpe-input", -1);

	// Apply sends both; the page shows what the engine has, still of the input selected.
	click(app, "#apply");
	CHECK(open(app));
	CHECK(port(app.call("midi.ports"), "Keys", true).at("mpe").at("mode") == "lower");
	CHECK(port(app.call("midi.ports"), "Pads", true).at("mpe").at("mode") == "upper");
	CHECK(selected(app, "mpe-input") == "Pads");
	CHECK(element(app, fields + "select.mpe-mode").at("value") == "upper");
	// The zone got the 15 member channels it can have.
	CHECK(port(app.call("midi.ports"), "Keys", true).at("mpe").at("channels") == 15);
	choose(app, "#mpe-input", 1);
	CHECK(element(app, fields + "select.mpe-channels").at("value") == "15");
}

TEST_CASE("the studio setup dialog's Cancel drops the changes, Apply sends them and stays open", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	openDialog(app);
	click(app, "#devices-device");
	choose(app, "#block-size", 3); // 32, three before 256
	click(app, "#cancel");
	CHECK(closed(app));
	CHECK(app.call("audio.get").at("device").at("blockSize") == 256);

	// Multi-processing changes while the device runs: the dialog stops it for that and starts it again.
	app.call("audio.start");
	const bool multiProcessing = app.call("audio.get").at("processing").at("multiProcessing").get<bool>();
	openDialog(app);
	click(app, "#multi-processing");
	click(app, "#apply");
	CHECK(open(app));
	Json status = app.call("audio.get");
	CHECK(status.at("processing").at("multiProcessing") == !multiProcessing);
	CHECK(status.at("running") == true);
	CHECK(element(app, "#studio-setup-message").value("text", "").empty());

	// The level of anticipative processing, which shows its latency, applies while the device runs.
	CHECK(element(app, "#prefetch").at("value") == "off");
	choose(app, "#prefetch", -4);
	CHECK_THAT(selected(app, "prefetch"), ContainsSubstring("170.7"));
	click(app, "#apply");
	CHECK(open(app));
	status = app.call("audio.get");
	CHECK(status.at("prefetch").at("level") == "extra");
	CHECK(status.at("running") == true);
	CHECK(element(app, "#prefetch").at("value") == "extra");

	// What the engine refuses stays in the dialog, with the message.
	type(app, "#record-shift", 0, "soon");
	click(app, "#ok");
	CHECK(open(app));
	CHECK_THAT(element(app, "#studio-setup-message").value("text", ""), ContainsSubstring("Record Shift"));

	// Reset opens the device again, through the engine.
	click(app, "#reset-device");
	REQUIRE(app.waitUntil([&app] { return !lastRun(app, "audio.reset").is_null(); }));
	app.ui().key(std::nullopt, "Escape");
	CHECK(closed(app));
	app.call("audio.stop");
}

TEST_CASE("the studio setup dialog changes Adjust for Record Latency through the engine", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	openDialog(app);
	CHECK(element(app, "#adjust-record-latency").at("attributes").contains("checked"));
	click(app, "#adjust-record-latency");
	click(app, "#apply");
	CHECK(open(app));
	CHECK(app.call("audio.get").at("device").at("adjustRecordLatency") == false);
	CHECK(!element(app, "#adjust-record-latency").at("attributes").contains("checked"));
	click(app, "#adjust-record-latency");
	click(app, "#ok");
	CHECK(closed(app));
	CHECK(app.call("audio.get").at("device").at("adjustRecordLatency") == true);
}

TEST_CASE("the studio setup dialog keeps a sample rate and buffer size that the driver's standard lists lack", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	app.call("audio.setDevice", {{"sampleRate", 22050}, {"blockSize", 100}});
	openDialog(app);
	click(app, "#devices-device");
	CHECK(element(app, "#sample-rate").at("value") == "22050");
	CHECK(element(app, "#block-size").at("value") == "100");

	// Something else changes, and OK leaves the device as it is.
	click(app, "#devices-midi");
	type(app, "#midi-ports input.show-as", 0, "My keys");
	click(app, "#ok");
	CHECK(closed(app));
	const Json device = app.call("audio.get").at("device");
	CHECK(device.at("sampleRate") == 22050.0);
	CHECK(device.at("blockSize") == 100);
	CHECK(lastRun(app, "audio.set").is_null());
}

TEST_CASE("the studio setup dialog switches the audio driver through the engine", "[ui]")
{
	test::UiApp app({900, 640}, keyboard(), fakeInterface());
	app.call("audio.start");
	openDialog(app);
	CHECK(selected(app, "driver") == "dummy - Dummy device");
	choose(app, "#driver", 1); // the fake interface, listed before the dummy device
	CHECK(selected(app, "driver") == "fake - Fake interface");
	click(app, "#apply");
	CHECK(open(app));
	// The new driver runs as the old one did, and the app opens it again when it starts.
	CHECK(lastRun(app, "audio.setDevice") == Json{{"backend", "fake"}, {"device", "fake-1"}, {"remember", true}});
	const Json status = app.call("audio.get");
	CHECK(status.at("device").at("id") == "fake-1");
	CHECK(status.at("running") == true);
	CHECK(app.call("settings.get", {{"key", "audio.backend"}}).at("value") == "fake");
	CHECK(app.call("settings.get", {{"key", "audio.device"}}).at("value") == "fake-1");
	CHECK(element(app, "#devices-device").at("text") == "Fake interface");
	CHECK(element(app, "#studio-setup-message").value("text", "").empty());
	app.call("audio.stop");
}

TEST_CASE("the studio setup dialog says why the device chosen last can't be used while the dummy device plays", "[ui]")
{
	test::UiApp app({900, 640}, keyboard(), fakeInterface());
	app.call("audio.setDevice", {{"backend", "fake"}, {"device", "fake-9"}, {"fallBackToDummy", true}});
	openDialog(app);
	CHECK(selected(app, "driver") == "dummy - Dummy device");
	CHECK(element(app, "#studio-setup-message").value("text", "") ==
		"Cannot use fake - fake-9: no device fake-9; the dummy device plays instead");

	// Another driver that opens ends it.
	choose(app, "#driver", 1);
	click(app, "#apply");
	CHECK(app.call("audio.get").at("failed").is_null());
	CHECK(element(app, "#studio-setup-message").value("text", "").empty());
}

TEST_CASE("the studio setup dialog says why the audio device plays without inputs (#2935)", "[ui]")
{
	test::UiApp app({900, 640}, keyboard(), fakeInterface("Mic: another application uses it"));
	app.call("audio.setDevice", {{"backend", "fake"}});
	openDialog(app);
	CHECK(element(app, "#studio-setup-message").value("text", "") ==
		"fake - Fake interface plays without inputs: Mic: another application uses it");
}

TEST_CASE("a fallback to the dummy device is shown as a notice outside studio setup", "[ui]")
{
	test::UiApp app({900, 640}, keyboard(), fakeInterface());
	app.call("audio.setDevice", {{"backend", "fake"}, {"device", "fake-9"}, {"fallBackToDummy", true}});
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#project-error-dialog").empty(); }));
	CHECK(element(app, "#project-error-title").value("text", "") == "Audio Device");
	CHECK(element(app, "#project-error-message").value("text", "") ==
		"Cannot use fake - fake-9: no device fake-9; the dummy device plays instead");
	click(app, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#project-error-dialog").empty(); }));
}

TEST_CASE(
	"the studio setup dialog's Apply makes the fallback that plays for a device that failed the user's choice", "[ui]")
{
	test::UiApp app({900, 640}, keyboard(), fakeInterface());
	app.call(
		"audio.setDevice", {{"backend", "fake"}, {"device", "fake-9"}, {"blockSize", 128}, {"fallBackToDummy", true}});
	openDialog(app);
	CHECK(selected(app, "driver") == "dummy - Dummy device");

	// Apply and OK without the driver list touched leave the user's choice for the next start.
	const Json fellBack = lastRun(app, "audio.setDevice");
	click(app, "#apply");
	CHECK(lastRun(app, "audio.setDevice") == fellBack);
	CHECK(app.call("audio.get").at("failed").is_object());
	CHECK(app.call("settings.get", {{"key", "audio.backend"}}).at("value").get<std::string>().empty());
	click(app, "#ok");
	CHECK(closed(app));
	CHECK(lastRun(app, "audio.setDevice") == fellBack);
	CHECK(app.call("audio.get").at("failed").is_object());
	CHECK(app.call("settings.get", {{"key", "audio.backend"}}).at("value").get<std::string>().empty());
	openDialog(app);

	// The driver that plays picked in the list: Apply saves it, at the block size it plays with.
	choose(app, "#driver", 1);
	choose(app, "#driver", -1);
	CHECK(selected(app, "driver") == "dummy - Dummy device");
	click(app, "#apply");
	CHECK(open(app));
	CHECK(lastRun(app, "audio.setDevice") == Json{{"backend", "dummy"}, {"device", "dummy"}, {"remember", true}});
	const Json status = app.call("audio.get");
	CHECK(status.at("failed").is_null());
	CHECK(status.at("device").at("blockSize") == 128);
	CHECK(app.call("settings.get", {{"key", "audio.backend"}}).at("value") == "dummy");
	CHECK(element(app, "#studio-setup-message").value("text", "").empty());

	// With the fallback device default, the message names the backend's default device that plays instead.
	app.call("settings.set", {{"key", "audio.fallbackDevice"}, {"value", "default"}});
	app.call("audio.setDevice", {{"backend", "fake"}, {"device", "fake-9"}, {"fallBackToDummy", true}});
	click(app, "#cancel");
	openDialog(app);
	CHECK(element(app, "#studio-setup-message").value("text", "") ==
		"Cannot use fake - fake-9: no device fake-9; fake - Fake interface plays instead");
	click(app, "#cancel");
}

TEST_CASE("the studio setup dialog leaves the clock source alone when the device reports none as current", "[ui]")
{
	test::UiApp app({900, 640}, keyboard(), fakeInterface());
	app.call("audio.setDevice", {{"backend", "fake"}, {"device", "fake-1"}});
	REQUIRE(app.call("audio.get").at("device").at("clockSource").is_null());
	openDialog(app);
	click(app, "#devices-device");
	CHECK(selected(app, "clock-source").empty());
	click(app, "#ok");
	CHECK(closed(app));
	CHECK(lastRun(app, "audio.set").is_null());

	// A clock source the user picks is sent.
	openDialog(app);
	click(app, "#devices-device");
	click(app, "#clock-source");
	app.ui().key(std::nullopt, "Down");
	click(app, "#clock-source");
	CHECK(selected(app, "clock-source") == "Internal");
	click(app, "#ok");
	CHECK(closed(app));
	CHECK(lastRun(app, "audio.set") == Json{{"clockSource", "Internal"}});
}

TEST_CASE("a CoreAudio device's control panel button opens its configuration application", "[ui]")
{
	std::vector<std::unique_ptr<audio::Backend>> backends;
	backends.push_back(std::make_unique<FakeBackend>("", "coreaudio"));
	backends.push_back(std::make_unique<audio::DummyBackend>());
	test::UiApp app({900, 640}, keyboard(), std::move(backends));
	openDialog(app);
	CHECK(element(app, "#control-panel").at("text") == "Control Panel");
	click(app, "#cancel");
	CHECK(closed(app));
	app.call("audio.setDevice", {{"backend", "coreaudio"}, {"device", "fake-1"}});
	openDialog(app);
	CHECK(element(app, "#control-panel").at("text") == "Open Config App");
	click(app, "#cancel");
}

TEST_CASE("the studio setup command brings the open dialog to the front instead of opening another", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	openDialog(app);
	click(app, "#devices-device");
	type(app, "#audio-ports input.show-as", 0, "Mic");

	// MCP and Lua can run it while the dialog is open; the dialog keeps what the user changed in it.
	app.keys().run("dialog.studioSetup", Json::object(), app.main(), nullptr);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(app, "#studio-setup").size() == 1);
	CHECK(elements(app, "#audio-ports input.show-as")[0].at("value") == "Mic");
	click(app, "#ok");
	CHECK(closed(app));
	CHECK(app.call("audio.ports").at("inputs")[0].at("showAs") == "Mic");

	// Once closed, it opens again.
	openDialog(app);
	CHECK(elements(app, "#studio-setup").size() == 1);
}

TEST_CASE("the studio setup dialog's Track Quick Controls page sets up the remote input and learns controls", "[ui]")
{
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Keys");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	test::UiApp app({900, 640}, std::move(backends));
	openDialog(app);
	click(app, "#devices-remote");
	CHECK(element(app, "#page-remote").at("visible") == true);
	CHECK(selected(app, "remote-input") == "None");
	CHECK_FALSE(element(app, "#remote-pickup").at("attributes").contains("checked"));
	CHECK(elements(app, "#page-remote .remote-control").size() == 8);

	// Pick the MIDI input and pick-up mode, and Apply sends them.
	choose(app, "#remote-input", -1); // dummy - Keys
	CHECK(selected(app, "remote-input") == "dummy - Keys");
	click(app, "#remote-pickup");
	click(app, "#apply");
	CHECK(app.call("quickControl.remote").at("input") == "dummy/in/Keys");
	CHECK(app.call("quickControl.remote").at("pickup") == true);

	// Learn, pick QuickControl 1, and move a control on the keyboard.
	click(app, "#remote-learn");
	click(app, "#page-remote .remote-control[slot=\"0\"]");
	CHECK(app.call("quickControl.remote").at("learn") == 0);
	const std::unique_ptr<midi::Output> keys = dummy.openOutput("Keys");
	audio::MidiMessage message;
	message.size = 3;
	message.bytes = {0xB0, 7, 100};
	keys->send(message, hostTime() - 1000000000);
	if (!app.call("audio.get").at("running").get<bool>())
		app.call("audio.render", {{"frames", 128}});
	const auto cell = [&](const std::string& name)
	{
		const Json found = elements(app, "#page-remote .remote-control[slot=\"0\"] ." + name);
		return found.empty() ? std::string() : found[0].value("text", std::string());
	};
	CHECK(app.waitUntil([&] { return cell("remote-controller") == "CC 7"; }));
	CHECK(cell("remote-status") == "Control Change");
	CHECK(cell("remote-channel") == "Ch 1");
	CHECK(app.call("quickControl.remote").at("controls")[0] == Json{{"channel", 0}, {"controller", 7}});

	// OK closes, and the dialog opens again with the remote setup.
	click(app, "#ok");
	CHECK(closed(app));
	CHECK(app.call("quickControl.remote").at("learn").is_null());
	openDialog(app);
	click(app, "#devices-remote");
	CHECK(selected(app, "remote-input") == "dummy - Keys");
	CHECK(element(app, "#remote-pickup").at("attributes").contains("checked"));
	CHECK(cell("remote-controller") == "CC 7");
	click(app, "#cancel");
	CHECK(closed(app));
}

TEST_CASE("the studio setup dialog's Global Quick Controls page sets up the remote input and learns controls", "[ui]")
{
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Keys");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	test::UiApp app({900, 640}, std::move(backends));
	openDialog(app);
	click(app, "#devices-global-remote");
	CHECK(element(app, "#page-global-remote").at("visible") == true);
	CHECK(element(app, "#page-remote").at("visible") == false);
	CHECK(selected(app, "global-remote-input") == "None");
	CHECK_FALSE(element(app, "#global-remote-pickup").at("attributes").contains("checked"));
	CHECK(elements(app, "#page-global-remote .remote-control").size() == 8);

	// Pick the MIDI input and pick-up mode, and Apply sends them.
	choose(app, "#global-remote-input", -1); // dummy - Keys
	CHECK(selected(app, "global-remote-input") == "dummy - Keys");
	click(app, "#global-remote-pickup");
	click(app, "#apply");
	CHECK(app.call("quickControl.globalRemote").at("input") == "dummy/in/Keys");
	CHECK(app.call("quickControl.globalRemote").at("pickup") == true);
	CHECK(app.call("quickControl.remote").at("input") == "");

	// Learn, pick QuickControl 1, and move a control on the keyboard.
	click(app, "#global-remote-learn");
	click(app, "#page-global-remote .remote-control[slot=\"0\"]");
	CHECK(app.call("quickControl.globalRemote").at("learn") == 0);
	const std::unique_ptr<midi::Output> keys = dummy.openOutput("Keys");
	audio::MidiMessage message;
	message.size = 3;
	message.bytes = {0xB0, 7, 100};
	keys->send(message, hostTime() - 1000000000);
	if (!app.call("audio.get").at("running").get<bool>())
		app.call("audio.render", {{"frames", 128}});
	const auto cell = [&](const std::string& name)
	{
		const Json found = elements(app, "#page-global-remote .remote-control[slot=\"0\"] ." + name);
		return found.empty() ? std::string() : found[0].value("text", std::string());
	};
	CHECK(app.waitUntil([&] { return cell("remote-controller") == "CC 7"; }));
	CHECK(cell("remote-status") == "Control Change");
	CHECK(cell("remote-channel") == "Ch 1");
	CHECK(app.call("quickControl.globalRemote").at("controls")[0] == Json{{"channel", 0}, {"controller", 7}});

	// OK closes, stops learning, and the dialog opens again with the remote setup.
	click(app, "#ok");
	CHECK(closed(app));
	CHECK(app.call("quickControl.globalRemote").at("learn").is_null());
	openDialog(app);
	click(app, "#devices-global-remote");
	CHECK(selected(app, "global-remote-input") == "dummy - Keys");
	CHECK(element(app, "#global-remote-pickup").at("attributes").contains("checked"));
	CHECK(cell("remote-controller") == "CC 7");
	click(app, "#cancel");
	CHECK(closed(app));
}

TEST_CASE("the quick controls' remote pages pick the MIDI output their values go to", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	openDialog(app);
	click(app, "#devices-remote");
	CHECK(selected(app, "remote-output") == "None");
	pick(app, "remote-output", "dummy - Keys");
	click(app, "#devices-global-remote");
	pick(app, "global-remote-output", "dummy - Keys");
	click(app, "#ok");
	CHECK(closed(app));
	CHECK(app.call("quickControl.remote").at("output") == "dummy/out/Keys");
	CHECK(app.call("quickControl.globalRemote").at("output") == "dummy/out/Keys");
}

TEST_CASE("the studio setup dialog's Generic Remote page sets up controls, banks and assignments", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	app.call("track.add", {{"type", "audio"}, {"name", "Bass"}});
	openDialog(app);
	click(app, "#devices-generic-remote");
	CHECK(element(app, "#page-generic-remote").at("visible") == true);
	pick(app, "generic-input", "dummy - Keys");
	pick(app, "generic-output", "dummy - Keys");
	type(app, "#generic-smart-switch", 0, "300");
	click(app, "#generic-auto-select");

	// Two controls, the first with its fields changed, which its rows in both tables show.
	click(app, "#generic-add");
	click(app, "#generic-add");
	CHECK(cells(app, "generic-controls", 2) ==
		std::vector<std::string>{"Control 2", "Controller", "1", "0", "127", "Receive"});
	click(app, "#generic-controls tr[control=\"1\"]");
	type(app, "#generic-control-name", 0, "Knob");
	pick(app, "generic-control-status", "Pitchbend");
	pick(app, "generic-control-channel", "3");
	type(app, "#generic-control-max", 0, "16383");
	click(app, "#generic-transmit");
	CHECK(cells(app, "generic-controls", 1) ==
		std::vector<std::string>{"Knob", "Pitchbend", "3", "0", "16383", "Receive, Transmit"});

	// The first control moves the first channel's pan, the second runs a command.
	pick(app, "generic-device", "Mixer");
	CHECK(selected(app, "generic-category") == "Selected");
	pick(app, "generic-category", "1 - Bass");
	pick(app, "generic-action", "Pan");
	click(app, "#generic-notAutomated");
	CHECK(cells(app, "generic-assignments", 1) ==
		std::vector<std::string>{"Knob", "Mixer", "1 - Bass", "Pan", "Not Automated"});
	click(app, "#generic-assignments tr[control=\"2\"]");
	pick(app, "generic-device", "Command");
	pick(app, "generic-category", "window");
	pick(app, "generic-action", "studioSetup");
	CHECK(cells(app, "generic-assignments", 2) ==
		std::vector<std::string>{"Control 2", "Command", "window", "studioSetup", "Push Button"});
	pick(app, "generic-category", "history");
	pick(app, "generic-action", "undo");

	// A second bank without assignments; nothing reaches the engine before Apply.
	click(app, "#generic-add-bank");
	CHECK(selected(app, "generic-bank") == "Bank 2");
	CHECK(cells(app, "generic-assignments", 1) == std::vector<std::string>{"Knob", "None", "", "", ""});
	type(app, "#generic-bank-name", 0, "Knobs");
	click(app, "#generic-rename-bank");
	CHECK(selected(app, "generic-bank") == "Knobs");
	CHECK(app.call("genericRemote.setup").at("controls").empty());
	click(app, "#apply");
	const Json saved = app.call("genericRemote.setup");
	INFO(saved.dump());
	CHECK(saved.at("input") == "dummy/in/Keys");
	CHECK(saved.at("output") == "dummy/out/Keys");
	CHECK(saved.at("smartSwitchDelay") == 300);
	CHECK(saved.at("autoSelect") == true);
	CHECK(saved.at("bank") == 1);
	REQUIRE(saved.at("controls").size() == 2);
	CHECK(saved.at("controls")[0] ==
		Json{{"name", "Knob"}, {"status", "pitchBend"}, {"channel", 2}, {"address", 0}, {"maxValue", 16383},
			{"receive", true}, {"transmit", true}, {"relative", false}, {"pickup", false}});
	REQUIRE(saved.at("banks").size() == 2);
	CHECK(saved.at("banks")[0].at("assignments") ==
		Json::array({Json{{"target", {{"type", "parameter"}, {"channel", 0}, {"target", {{"type", "pan"}}}}},
						 {"pushButton", false}, {"toggle", false}, {"notAutomated", true}},
			Json{{"target", {{"type", "command"}, {"command", "history.undo"}, {"parameters", Json::object()}}},
				{"pushButton", true}, {"toggle", false}, {"notAutomated", false}}}));
	CHECK(saved.at("banks")[1] == Json{{"name", "Knobs"}, {"assignments", Json::array({nullptr, nullptr})}});

	// A number that isn't one keeps the dialog open with the message, and nothing is sent.
	type(app, "#generic-control-address", 0, "high");
	click(app, "#ok");
	CHECK_THAT(element(app, "#studio-setup-message").value("text", std::string()), ContainsSubstring("Address"));
	CHECK(app.call("genericRemote.setup") == saved);
	click(app, "#devices-generic-remote");

	// Delete takes the control out of every bank; Cancel drops what wasn't applied.
	click(app, "#generic-controls tr[control=\"1\"]");
	click(app, "#generic-delete");
	click(app, "#generic-delete-bank");
	CHECK(cells(app, "generic-controls", 1).at(0) == "Control 2");
	CHECK(cells(app, "generic-assignments", 1).at(1) == "Command");
	click(app, "#cancel");
	CHECK(closed(app));
	CHECK(app.call("genericRemote.setup") == saved);
}

TEST_CASE("the Generic Remote page assigns the volume of busses and a MIDI track's volume and pan", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	app.call("track.add", {{"type", "midi"}, {"name", "Notes"}});
	const auto bus = app.call("bus.add", {{"direction", "output"}, {"name", "Phones"}}).at("bus").at("id");
	int position = -1;
	const Json project = app.call("project.get");
	for (const Json& each : project.at("busses"))
		if (each.at("direction") == "output" && each.at("parent") == 0)
			++position; // the bus just added is the last one
	openDialog(app);
	click(app, "#devices-generic-remote");
	click(app, "#generic-add");
	click(app, "#generic-add");

	const std::string phones = "Output " + std::to_string(position + 1) + " - Phones";
	click(app, "#generic-controls tr[control=\"1\"]");
	pick(app, "generic-device", "Mixer");
	pick(app, "generic-category", phones);
	CHECK(selected(app, "generic-action") == "Volume");
	CHECK(test::selectOptions(app, "#generic-action").size() == 1);
	CHECK(cells(app, "generic-assignments", 1) == std::vector<std::string>{"Control 1", "Mixer", phones, "Volume", ""});
	click(app, "#generic-controls tr[control=\"2\"]");
	pick(app, "generic-device", "Mixer");
	pick(app, "generic-category", phones); // and from a bus back to a channel
	pick(app, "generic-category", "1 - Notes");
	pick(app, "generic-action", "Pan");
	CHECK(
		cells(app, "generic-assignments", 2) == std::vector<std::string>{"Control 2", "Mixer", "1 - Notes", "Pan", ""});
	click(app, "#apply");

	const Json assigned = app.call("genericRemote.setup").at("banks")[0].at("assignments");
	CHECK(assigned.at(0).at("target") ==
		Json{{"type", "parameter"}, {"bus", "output"}, {"channel", position}, {"target", {{"type", "volume"}}}});
	CHECK(assigned.at(1).at("target") == Json{{"type", "parameter"}, {"channel", 0}, {"target", {{"type", "pan"}}}});

	// A bus that isn't there any more stays assigned, by its position.
	click(app, "#cancel");
	CHECK(closed(app));
	app.call("bus.remove", {{"bus", bus}});
	openDialog(app);
	click(app, "#devices-generic-remote");
	click(app, "#generic-controls tr[control=\"1\"]");
	CHECK_THAT(selected(app, "generic-category"), ContainsSubstring("Output " + std::to_string(position + 1)));
	CHECK(selected(app, "generic-action") == "Volume");
}

TEST_CASE("the Generic Remote page keeps what isn't applied yet when a number is wrong", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	openDialog(app);
	click(app, "#devices-generic-remote");
	const Json before = app.call("genericRemote.setup");
	pick(app, "generic-input", "dummy - Keys");
	type(app, "#generic-smart-switch", 0, "\"soon\"");
	click(app, "#generic-auto-select");
	click(app, "#generic-add");
	click(app, "#generic-add");
	pick(app, "generic-device", "Command");
	pick(app, "generic-category", "window");
	pick(app, "generic-action", "studioSetup");
	type(app, "#generic-control-address", 0, "high");
	const std::vector<std::string> control = {"Control 2", "Controller", "1", "high", "127", "Receive"};
	const std::vector<std::string> assignment = {"Control 2", "Command", "window", "studioSetup", "Push Button"};

	// OK, Apply and Reset show the pages again, and this one still has everything.
	for (const char* button : {"#ok", "#apply", "#reset-device"})
	{
		INFO(button);
		click(app, button);
		CHECK(app.call("genericRemote.setup") == before);
		click(app, "#devices-generic-remote");
		CHECK(selected(app, "generic-input") == "dummy - Keys");
		CHECK(element(app, "#generic-smart-switch").at("value") == "\"soon\"");
		CHECK(element(app, "#generic-auto-select").at("attributes").contains("checked"));
		REQUIRE(elements(app, "#generic-controls tr").size() == 2);
		CHECK(cells(app, "generic-controls", 2) == control);
		CHECK(cells(app, "generic-assignments", 2) == assignment);
	}

	// With the numbers corrected, OK saves it all, the user interface's command as uiCommand.
	type(app, "#generic-smart-switch", 0, "300");
	type(app, "#generic-control-address", 0, "74");
	click(app, "#ok");
	CHECK(closed(app));
	const Json saved = app.call("genericRemote.setup");
	INFO(saved.dump());
	CHECK(saved.at("input") == "dummy/in/Keys");
	CHECK(saved.at("smartSwitchDelay") == 300);
	CHECK(saved.at("autoSelect") == true);
	REQUIRE(saved.at("controls").size() == 2);
	CHECK(saved.at("controls")[1].at("address") == 74);
	CHECK(saved.at("banks")[0].at("assignments") ==
		Json::array({nullptr,
			Json{{"target", {{"type", "uiCommand"}, {"command", "window.studioSetup"}, {"parameters", Json::object()}}},
				{"pushButton", true}, {"toggle", false}, {"notAutomated", false}}}));
}

TEST_CASE("the Generic Remote page learns a control and imports and exports setup files", "[ui]")
{
	std::vector<std::unique_ptr<midi::Backend>> backends = keyboard();
	auto& dummy = dynamic_cast<midi::DummyBackend&>(*backends.front());
	test::UiApp app({900, 640}, std::move(backends));
	openDialog(app);
	click(app, "#devices-generic-remote");
	pick(app, "generic-input", "dummy - Keys");
	click(app, "#generic-add");

	// Learn sends the page's setup, so that the engine has the control to learn.
	click(app, "#generic-learn");
	click(app, "#generic-controls tr[control=\"1\"]");
	CHECK(app.call("genericRemote.setup").at("learn") == 0);
	const std::unique_ptr<midi::Output> keys = dummy.openOutput("Keys");
	audio::MidiMessage message;
	message.size = 3;
	message.bytes = {0x94, 60, 100};
	keys->send(message, hostTime() - 1000000000);
	if (!app.call("audio.get").at("running").get<bool>())
		app.call("audio.render", {{"frames", 128}});
	CHECK(app.waitUntil([&] { return cells(app, "generic-controls", 1).at(1) == "Note On"; }));
	CHECK(cells(app, "generic-controls", 1) ==
		std::vector<std::string>{"Control 1", "Note On", "5", "60", "127", "Receive"});

	const test::TempDir folder;
	const auto answer = [&](const std::string& button)
	{
		click(app, button);
		REQUIRE(app.waitUntil([&] { return app.shell().fileDialogs().size() == 1; }));
		app.shell().answerFileDialog(app.shell().fileDialogs().begin()->first, {folder.path() / "remote.xml"});
		app.shell().step(std::chrono::milliseconds(0));
	};
	answer("#generic-export");
	REQUIRE(std::filesystem::exists(folder.path() / "remote.xml"));
	click(app, "#generic-delete");
	CHECK(elements(app, "#generic-controls tr").empty());
	answer("#generic-import");
	CHECK(app.waitUntil([&] { return elements(app, "#generic-controls tr").size() == 1; }));
	CHECK(cells(app, "generic-controls", 1).at(1) == "Note On");

	// Closing the dialog ends a Learn that waits.
	click(app, "#generic-controls tr[control=\"1\"]");
	CHECK(app.call("genericRemote.setup").at("learn") == 0);
	click(app, "#cancel");
	CHECK(closed(app));
	CHECK(app.waitUntil([&] { return app.call("genericRemote.setup").at("learn").is_null(); }));
}

TEST_CASE("the generic remote runs commands of the user interface and selects the track it moves", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("track.add", {{"type", "audio"}});
	const Json second = app.call("track.add", {{"type", "audio"}}).at("track").at("id");
	const auto control = [](int address)
	{
		return Json{{"name", "x"}, {"status", "cc"}, {"channel", 0}, {"address", address}, {"maxValue", 127},
			{"receive", true}, {"relative", false}, {"pickup", false}};
	};
	app.call("genericRemote.set",
		{{"autoSelect", true}, {"controls", Json::array({control(1), control(2)})},
			{"banks",
				Json::array({Json{{"name", "a"},
					{"assignments",
						Json::array(
							{Json{{"target", {{"type", "parameter"}, {"channel", 1}, {"target", {{"type", "pan"}}}}},
								 {"pushButton", false}, {"toggle", false}},
								Json{{"target", {{"type", "uiCommand"}, {"command", "dialog.studioSetup"}}},
									{"pushButton", true}, {"toggle", false}}})}}})}});
	const auto move = [&](int address)
	{
		app.call("genericRemote.remoteInput",
			{{"events", Json::array({Json{{"status", 0xB0}, {"channel", 0}, {"data1", address}, {"data2", 127}}})}});
	};
	// The project window's selection moves the track quick controls' focus, too.
	move(1);
	CHECK(app.waitUntil([&] { return app.call("quickControl.remote").at("track") == second; }));
	move(2);
	CHECK(app.waitUntil([&] { return open(app); }));

	// And so does a controller surface (#193).
	click(app, "#cancel");
	CHECK(closed(app));
	const Json command = {{"type", "uiCommand"}, {"command", "dialog.studioSetup"}};
	app.call("controllerSurface.define",
		{{"vendor", "Acme"}, {"model", "Mini"},
			{"controls",
				Json::array(
					{Json{{"name", "Setup"}, {"type", "button"}, {"message", {{"status", "cc"}, {"number", 3}}}}})},
			{"pages", Json::array({Json{{"name", "Mix"}, {"mappings", {{"Setup", {{"target", command}}}}}}})}});
	app.call("controllerSurface.remoteInput",
		{{"surface", "Acme/Mini"},
			{"events", Json::array({Json{{"status", 0xB0}, {"channel", 0}, {"data1", 3}, {"data2", 127}}})}});
	CHECK(app.waitUntil([&] { return open(app); }));
}

TEST_CASE("the studio setup dialog's Joystick page deactivates a joystick, and Cancel keeps it active", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	app.call("joystick.devices", {{"devices", Json::array({Json{{"id", "flight-1"}, {"name", "Flight Stick"}}})}});
	openDialog(app);
	click(app, "#devices-joystick");
	CHECK(element(app, "#page-joystick").at("visible") == true);
	CHECK(element(app, "#page-joystick").at("text").get<std::string>().find("Flight Stick") != std::string::npos);
	CHECK(element(app, "#page-joystick input.joystick-enabled").at("attributes").contains("checked"));

	// Deactivating it reaches the engine with Apply; nothing happens before.
	click(app, "#page-joystick input.joystick-enabled");
	CHECK(!element(app, "#page-joystick input.joystick-enabled").at("attributes").contains("checked"));
	CHECK(app.call("joystick.list").at("devices")[0].at("enabled") == true);
	click(app, "#apply");
	CHECK(app.call("joystick.list").at("devices")[0].at("enabled") == false);
	CHECK(!element(app, "#page-joystick input.joystick-enabled").at("attributes").contains("checked"));

	// Cancel drops a change: it stays deactivated.
	click(app, "#page-joystick input.joystick-enabled");
	CHECK(element(app, "#page-joystick input.joystick-enabled").at("attributes").contains("checked"));
	click(app, "#cancel");
	CHECK(closed(app));
	CHECK(app.call("joystick.list").at("devices")[0].at("enabled") == false);

	// With no joystick connected the page says so.
	app.call("joystick.devices", {{"devices", Json::array()}});
	openDialog(app);
	click(app, "#devices-joystick");
	CHECK(elements(app, "#page-joystick input.joystick-enabled").empty());
	CHECK(element(app, "#page-joystick").at("text").get<std::string>().find("No joystick") != std::string::npos);
	click(app, "#cancel");
	CHECK(closed(app));
}

TEST_CASE("the studio setup dialog's Joystick page follows changes after Apply and keeps them on OK", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	app.call("joystick.devices", {{"devices", Json::array({Json{{"id", "flight-1"}, {"name", "Flight Stick"}}})}});
	openDialog(app);
	click(app, "#devices-joystick");
	click(app, "#page-joystick input.joystick-enabled");
	click(app, "#apply");
	CHECK(app.call("joystick.list").at("devices")[0].at("enabled") == false);
	CHECK(!element(app, "#page-joystick input.joystick-enabled").at("attributes").contains("checked"));

	// A joystick connected while the dialog is open shows up after Apply.
	app.call("joystick.devices",
		{{"devices",
			Json::array({Json{{"id", "flight-1"}, {"name", "Flight Stick"}},
				Json{{"id", "flight-2"}, {"name", "Second Stick"}}})}});
	CHECK(app.waitUntil(
		[&]
		{
			return element(app, "#page-joystick").at("text").get<std::string>().find("Second Stick") !=
				std::string::npos;
		}));

	// A switch changed elsewhere reaches the page, and OK sends nothing that would undo it.
	app.call("joystick.set", {{"device", "flight-1"}, {"enabled", true}});
	CHECK(app.waitUntil(
		[&]
		{
			const Json boxes = elements(app, "#page-joystick input.joystick-enabled");
			return boxes.size() == 2 && boxes[0].at("attributes").contains("checked");
		}));
	click(app, "#ok");
	CHECK(closed(app));
	CHECK(app.call("joystick.list").at("devices")[0].at("enabled") == true);
}

TEST_CASE("the project window's selection focuses the track for the joystick", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("track.add", {{"type", "audio"}, {"name", "First"}});
	const engine::ObjectId second =
		app.call("track.add", {{"type", "audio"}, {"name", "Second"}}).at("track").at("id").get<engine::ObjectId>();
	const std::string row = "#track-list listitem[value=\"" + std::to_string(second) + "\"]";
	REQUIRE(app.waitUntil([&] { return !elements(app, row).empty(); }));
	click(app, row + " .track-name");
	CHECK(app.waitUntil([&] { return app.call("joystick.list").at("track") == second; }));
	CHECK(app.call("joystick.list").at("track") == second);
}

TEST_CASE("the studio setup dialog's Mackie Control page adds, sets and removes a device", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	openDialog(app);
	click(app, "#devices-mackie-control");
	CHECK(element(app, "#page-mackie-control").at("visible") == true);
	CHECK(app.call("mackieControl.list").at("devices").empty());

	// A device is added, and its ports, name and Enable Auto Select are set; nothing reaches the engine before Apply.
	REQUIRE(!elements(app, "#mackie-add").empty());
	click(app, "#mackie-add");
	CHECK(selected(app, "mackie-device") == "Mackie Control 1");
	pick(app, "mackie-input", "dummy - Keys");
	pick(app, "mackie-output", "dummy - Keys");
	type(app, "#mackie-name", 0, "Main");
	click(app, "#mackie-auto-select");
	click(app, "#mackie-relay-click");
	type(app, "#mackie-smart-switch", 0, "300");
	// A user command: the button, the category and the command. The button's list shows what it runs.
	pick(app, "mackie-button", "F2");
	pick(app, "mackie-category", "window");
	pick(app, "mackie-command", "pool");
	CHECK(selected(app, "mackie-button") == "F2 - window.pool");
	pick(app, "mackie-button", "Shift+F1");
	pick(app, "mackie-category", "transport");
	pick(app, "mackie-command", "play");
	pick(app, "mackie-button", "F3");
	CHECK(selected(app, "mackie-category") == "None");
	click(app, "#mackie-add");
	CHECK(selected(app, "mackie-device") == "Mackie Control 2");
	CHECK(app.call("mackieControl.list").at("devices").empty());

	click(app, "#apply");
	Json devices = app.call("mackieControl.list").at("devices");
	REQUIRE(devices.size() == 2);
	CHECK(devices[0].at("name") == "Main");
	CHECK(devices[0].at("input") == "dummy/in/Keys");
	CHECK(devices[0].at("output") == "dummy/out/Keys");
	CHECK(devices[0].at("autoSelect") == true);
	CHECK(devices[0].at("relayClick") == true);
	CHECK(devices[0].at("smartSwitchDelay") == 300);
	const Json& commands = devices[0].at("commands");
	REQUIRE(commands.size() == 2);
	CHECK(commands[0].at("button") == "F2");
	CHECK(commands[0].at("target").at("type") == "uiCommand");
	CHECK(commands[0].at("target").at("command") == "window.pool");
	CHECK(commands[1].at("button") == "Shift+F1");
	CHECK(commands[1].at("target").at("type") == "command");
	CHECK(commands[1].at("target").at("command") == "transport.play");
	CHECK(devices[1].at("name") == "Mackie Control 2");
	CHECK(devices[1].at("commands").empty());

	// Reset keeps the dialog open and sends the device everything again; the second device is removed, and OK saves.
	click(app, "#mackie-reset");
	CHECK(open(app));
	pick(app, "mackie-device", "Mackie Control 2");
	click(app, "#mackie-remove");
	pick(app, "mackie-button", "F2 - window.pool");
	pick(app, "mackie-category", "None"); // F2 runs nothing again
	CHECK(test::selectOptions(app, "#mackie-device").size() == 1);
	click(app, "#ok");
	CHECK(closed(app));
	devices = app.call("mackieControl.list").at("devices");
	REQUIRE(devices.size() == 1);
	CHECK(devices[0].at("name") == "Main");
	CHECK(devices[0].at("commands").size() == 1);
	CHECK(devices[0].at("input") == "dummy/in/Keys");
	CHECK(devices[0].at("autoSelect") == true);
	CHECK(devices[0].at("relayClick") == true);
	CHECK(devices[0].at("smartSwitchDelay") == 300);
}

TEST_CASE("the Mackie Control's EDIT opens and closes the channel settings window", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	app.appUi().showProject();
	app.call("mackieControl.add");
	const Json added = app.call("track.add", {{"type", "audio"}});
	const uint64_t track = added.at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil(
		[&]
		{
			app.appUi().trackList()->select({track});
			return app.appUi().trackList()->selection() == std::vector<uint64_t>{track};
		}));
	const auto press = [&]
	{
		app.call("mackieControl.remoteInput",
			{{"events", Json::array({{{"status", 0x90}, {"channel", 0}, {"data1", 51}, {"data2", 127}}})}});
	};
	const auto settings = [&] { return app.appUi().channelSettings() != nullptr; };
	press();
	REQUIRE(app.waitUntil(settings));
	press();
	CHECK(app.waitUntil([&] { return !settings(); }));
}

TEST_CASE("the Mackie Control's MIXER button opens and closes the mixer", "[ui]")
{
	test::UiApp app({900, 640}, keyboard());
	app.call("mackieControl.add");
	const auto press = [&]
	{
		app.call("mackieControl.remoteInput",
			{{"events", Json::array({{{"status", 0x90}, {"channel", 0}, {"data1", 78}, {"data2", 127}}})}});
	};
	const auto mixer = [&] { return app.appUi().mixer(1) != nullptr; };
	press();
	REQUIRE(app.waitUntil(mixer));
	press();
	CHECK(app.waitUntil([&] { return !mixer(); }));
}

TEST_CASE("the Mackie Control's PROJECT brings the project window to the front", "[ui]")
{
	// Remote Control Devices p. 50: the buttons of the window section act on the application's windows.
	test::UiApp app({900, 640}, keyboard());
	app.appUi().showProject();
	app.call("mackieControl.add");
	std::vector<ui::WindowId> raised;
	app.shell().onRaise([&raised](ui::WindowId id) { raised.push_back(id); });
	const auto press = [&](const std::vector<int>& notes)
	{
		Json events = Json::array();
		for (const int note : notes)
			events.push_back({{"status", 0x90}, {"channel", 0}, {"data1", note}, {"data2", 127}});
		for (const int note : notes)
			events.push_back({{"status", 0x80}, {"channel", 0}, {"data1", note}, {"data2", 0}});
		app.call("mackieControl.remoteInput", {{"events", events}});
	};

	// MIXER opens the mixer window, in front of the project window; PROJECT brings the project window in front.
	const auto mixer = [&] { return app.appUi().mixer(1) != nullptr; };
	press({78});
	REQUIRE(app.waitUntil(mixer));
	REQUIRE(app.shell().activeWindow() != nullptr);
	CHECK(app.shell().activeWindow()->id() != app.main().id());
	raised.clear();
	press({77});
	CHECK(app.waitUntil([&] { return raised == std::vector<ui::WindowId>{app.main().id()}; }));
	CHECK(mixer());
	CHECK(app.shell().activeWindow()->id() == app.main().id());
}

TEST_CASE("SHIFT and EDIT on the Mackie Control close the window that has the focus", "[ui]")
{
	// Remote Control Devices p. 51.
	test::UiApp app({900, 640}, keyboard());
	app.appUi().showProject();
	app.call("mackieControl.add");
	const auto press = [&](const std::vector<int>& notes)
	{
		Json events = Json::array();
		for (const int note : notes)
			events.push_back({{"status", 0x90}, {"channel", 0}, {"data1", note}, {"data2", 127}});
		for (const int note : notes)
			events.push_back({{"status", 0x80}, {"channel", 0}, {"data1", note}, {"data2", 0}});
		app.call("mackieControl.remoteInput", {{"events", events}});
	};
	const auto mixer = [&] { return app.appUi().mixer(1) != nullptr; };
	press({78});
	REQUIRE(app.waitUntil(mixer));
	REQUIRE(app.shell().activeWindow() != nullptr);
	REQUIRE(app.shell().activeWindow()->id() != app.main().id());
	press({83, 51}); // SHIFT and EDIT
	CHECK(app.waitUntil([&] { return !mixer(); }));
	// The project window, which wasn't the one with the focus, stays open.
	CHECK(app.shell().find(app.main().id()) != nullptr);
}
