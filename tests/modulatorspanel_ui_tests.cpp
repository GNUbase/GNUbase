// SPDX-License-Identifier: GPL-3.0-or-later
// The Modulators tab in the lower zone and its window (#187, docs/features/modulators.md), driven with ui::Automation
// as MCP's UI tools drive it: shown from the Project menu, the selected track's modulator slots filled with the types,
// modulators added from the tiles, changed with their parameters, bypass, name, side-chain routing, connections and
// presets, and removed; Keep track, Bypass All and Remove All Modulators of Track.
#include "uiapp.h"

#include "engine/engine.h"
#include "engine/plugins/pluginmanager.h"
#include "testutils/commandholds.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"
#include "ui/mixer.h"
#include "ui/tracklist.h"

#include "plugin/extensions.h"
#include "plugin/plugin.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/ElementDocument.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	struct Window
	{
		// The MIDI backends the app takes, by default the system's: a test that needs an input of its own gives a dummy
		// backend with a loopback port. pseudoLocalized shows the pseudo language, as --pseudo-localize does, and the
		// dp ratio is the one every test uses, 0.5, unless a test needs a control panel's width in dp.
		explicit Window(std::vector<std::unique_ptr<midi::Backend>> midiBackends = midi::makeBackends(),
			bool pseudoLocalized = false, float dpRatio = 0.5F)
			: app{{1200, 700}, std::move(midiBackends), pseudoLocalized}
		{
			app.appUi().showProject();
			app.setDpRatio(dpRatio);
			app.shell().step(std::chrono::milliseconds(0));
		}

		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			return app.call(command, parameters);
		}

		Json elements(const std::string& selector) { return app.ui().dom(std::nullopt, selector, 0).at("elements"); }

		bool hasClass(const std::string& selector, const std::string& name)
		{
			const Json found = elements(selector);
			if (found.size() != 1)
				return false;
			const Json classes = found[0].value("classes", Json::array());
			return std::find(classes.begin(), classes.end(), name) != classes.end();
		}

		std::string text(const std::string& selector)
		{
			const Json found = elements(selector);
			return found.size() == 1 ? found[0].value("text", std::string()) : std::string();
		}

		void click(const std::string& selector, int count = 1, const std::vector<std::string>& modifiers = {})
		{
			// The panel shows what the engine changed only once the event has arrived.
			wait([&] { return has(selector); });
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void clickIn(ui::WindowId window, const std::string& selector)
		{
			app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
			app.shell().step(std::chrono::milliseconds(0));
		}

		bool has(const std::string& selector)
		{
			return !app.ui().dom(std::nullopt, selector, 0).at("elements").empty();
		}

		// Drags from one element to another with the left button held, as a user moves a modulator.
		void drag(const std::string& from, const std::string& to)
		{
			REQUIRE(has(from));
			app.ui().drag(std::nullopt, {from, 0, std::nullopt}, {to, 0, std::nullopt});
			app.shell().step(std::chrono::milliseconds(0));
		}

		void key(const std::string& keys) { app.ui().key(std::nullopt, keys); }

		void type(const std::string& what) { app.ui().text(std::nullopt, what); }

		void step() { app.shell().step(std::chrono::milliseconds(0)); }

		template <typename Condition> bool wait(Condition condition)
		{
			return app.waitUntil(
				[&]
				{
					step();
					return condition();
				});
		}

		uint64_t addTrack(const std::string& type)
		{
			const Json added = call("track.add", {{"type", type}}).at("track");
			return added.at("id").get<uint64_t>();
		}

		Json find(const char* list, uint64_t id)
		{
			const Json project = call("project.get");
			for (const Json& each : project.at(list))
				if (each.at("id") == id)
					return each;
			return {};
		}

		void select(uint64_t track)
		{
			app.waitUntil(
				[&]
				{
					app.appUi().trackList()->select({track});
					return app.appUi().trackList()->selection() == std::vector<uint64_t>{track};
				});
		}

		// The destination of that name in the open list.
		std::string destination(const std::string& name)
		{
			const Json items = elements("#modulator-destinations-menu.open menuitem[action=destination]");
			for (const Json& item : items)
				if (item.value("text", std::string()) == name)
					return "#modulator-destinations-menu menuitem[data-index=\"" +
						item.at("attributes").at("data-index").get<std::string>() + "\"]";
			return {};
		}

		// Whether Add Connection's list has that destination. The list is made as it opens, so this opens it until the
		// parameters have arrived, once the slots show the button.
		bool listsDestination(const std::string& name)
		{
			const std::string add = "#modulators-slots .modulator-add-connection";
			return wait(
				[&]
				{
					if (destination(name).empty() && has(add))
						click(add);
					return !destination(name).empty();
				});
		}

		void addConnection(const std::string& name)
		{
			REQUIRE(listsDestination(name));
			click(destination(name));
		}

		// Opens the first modulator's Functions menu and moves over the item, which shows its submenu.
		void openFunctions(const std::string& submenu = {})
		{
			click("#modulators-slots .modulator-functions");
			REQUIRE(wait([&] { return has("#modulator-functions-menu.open"); }));
			if (!submenu.empty())
				app.ui().move(std::nullopt, {"#modulator-functions-menu menuitem[submenu=" + submenu + "]", 0, {}});
			step();
		}

		void openModulators()
		{
			app.keys().run("window.modulators", Json::object(), app.main(), nullptr);
			REQUIRE(wait([&] { return elements("#modulators-slots .modulator-slot").size() == 8; }));
		}

		Json modulators(uint64_t track) { return call("modulator.list", {{"track", track}}).at("modulators"); }

		// The names of the modulators in the panel's slots, in their order, as the panel shows them.
		std::vector<std::string> slotNames()
		{
			std::vector<std::string> list;
			for (const Json& each : elements("#modulators-slots .modulator .modulator-name"))
				list.push_back(each.value("attributes", Json::object()).value("value", std::string()));
			return list;
		}

		// The control panel that a modulator's Functions menu opens (p. 1068), and what it shows and its clicks. open
		// keeps the panel that is open already out, since a test may have two.
		ui::WindowId openPanel(ui::WindowId open = 0)
		{
			openFunctions();
			click("#modulator-functions-menu menuitem[action=openPanel]");
			ui::WindowId panel = 0;
			REQUIRE(wait(
				[&]
				{
					for (const ui::Window* each : app.shell().windows())
						if (each->id() != open &&
							!app.ui().dom(each->id(), "#modulator-panel", 0).at("elements").empty())
						{
							panel = each->id();
							return true;
						}
					return false;
				}));
			return panel;
		}

		bool panelHas(ui::WindowId panel, const std::string& selector)
		{
			return !app.ui().dom(panel, selector, 0).at("elements").empty();
		}

		std::string panelText(ui::WindowId panel, const std::string& selector)
		{
			const Json found = app.ui().dom(panel, selector, 0).at("elements");
			return found.size() == 1 ? found[0].value("text", std::string()) : std::string();
		}

		Json panelElements(ui::WindowId panel, const std::string& selector)
		{
			return app.ui().dom(panel, selector, 0).at("elements");
		}

		// The curve that a modulator graph draws: its steps or its nodes, as the display shows them.
		const ui::Curve* graphCurve()
		{
			Rml::ElementDocument* document = app.main().context().GetDocument(0);
			REQUIRE(document != nullptr);
			return dynamic_cast<const ui::Curve*>(
				document->QuerySelector("#modulators-slots .modulator-graph curve.wave"));
		}

		// What that curve shows at a position of the cycle, along the line it draws between its points.
		double graphLevelAt(double across)
		{
			const ui::Curve* curve = graphCurve();
			REQUIRE(curve != nullptr);
			const std::vector<ui::CurvePoint> points = curve->points();
			REQUIRE(!points.empty());
			const auto next = std::lower_bound(points.begin(), points.end(), across,
				[](const ui::CurvePoint& point, double at) { return point.position < at; });
			if (next == points.begin())
				return next->value;
			if (next == points.end())
				return points.back().value;
			const ui::CurvePoint& from = *(next - 1);
			const double span = next->position - from.position;
			if (span <= 0.0)
				return next->value;
			return from.value + ((next->value - from.value) * ((across - from.position) / span));
		}

		test::UiApp app;
	};

	// An effect whose parameter comes only when the test lets it, as a hosted plug-in's do when its host process
	// reports its list after the modulator list was read (#187, reference manual p. 1067). It polls in its blocks for
	// the test's flag and has its host read the list again, as a plug-in does that finds its parameters late.
	class LateParameters final : public plugin::Plugin, public plugin::Params
	{
	public:
		static constexpr uint32_t g_level = 1; // 0 to 1, at 0.5
		static std::atomic<bool> g_reported;   // what the test sets when the parameters come

		explicit LateParameters(plugin::Host& host) : m_host(host) {}
		const plugin::Descriptor& descriptor() const override
		{
			static const plugin::Descriptor descriptor{"test:lateparameters", "test",
				"org.gnubase.test.lateparameters", "Late Parameters", "GNUbase", "1", {"audio-effect"}};
			return descriptor;
		}
		bool init() override { return true; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		plugin::ProcessStatus process(const plugin::Process& /*process*/) noexcept override
		{
			if (g_reported.load(std::memory_order_acquire) && !m_asked)
			{
				m_asked = true;
				m_host.requestCallback(); // the host reads the list on its main thread
			}
			return plugin::ProcessStatus::Continue;
		}
		// The list is read again here, as a block may not ask for it.
		void onMainThread() override
		{
			if (auto* params = plugin::extension<plugin::HostParams>(m_host))
				params->rescanParams(plugin::HostParams::All);
		}
		void* extension(std::string_view id) override { return plugin::provide<plugin::Params>(this, id); }

		uint32_t paramCount() const override { return g_reported.load(std::memory_order_acquire) ? 1 : 0; }
		bool paramInfo(uint32_t index, plugin::ParamInfo& info) const override
		{
			if (index != 0)
				return false;
			info = plugin::ParamInfo{};
			info.id = g_level;
			info.name = "Level";
			info.flags = plugin::ParamInfo::Automatable;
			info.minimum = 0.0;
			info.maximum = 1.0;
			info.defaultValue = 0.5;
			return true;
		}
		bool paramValue(uint32_t param, double& value) const override
		{
			if (param != g_level)
				return false;
			value = 0.5;
			return true;
		}
		bool paramValueToText(uint32_t /*param*/, double /*value*/, std::string& /*text*/) const override { return false; }
		bool paramTextToValue(uint32_t /*param*/, std::string_view /*text*/, double& /*value*/) const override
		{
			return false;
		}
		bool paramChangesInterpolated() const override { return false; }
		void flushParams(const plugin::EventList& /*in*/, plugin::EventList& /*out*/) noexcept override {}

	private:
		plugin::Host& m_host;
		bool m_asked = false;
	};

	std::atomic<bool> LateParameters::g_reported{false};
}

TEST_CASE("the Modulators tab shows the selected track's slots and adds, changes and removes modulators", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	window.select(track);
	window.openModulators();
	// The empty slots show the modulator types as tiles.
	CHECK(window.wait([&] { return window.elements("#modulators-slots .modulator-tile").size() == 11; }));
	CHECK(window.modulators(track).empty());

	// A tile adds a modulator of its type (p. 1070).
	REQUIRE(window.wait([&] { return window.has("#modulators-slots .modulator-tile[data-type=lfo]"); }));
	window.click("#modulators-slots .modulator-tile[data-type=lfo]");
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .modulator").size() == 1; }));
	REQUIRE(window.wait([&] { return window.modulators(track).size() == 1; }));
	const Json lfo = window.modulators(track).at(0);
	CHECK(lfo.at("type") == "lfo");
	CHECK(lfo.at("name") == "LFO");

	// Its parameters show, and a change of one goes to the engine.
	const std::string frequency = "#modulators-slots .modulator valuefield[data-key=frequency]";
	REQUIRE(window.wait([&] { return window.elements(frequency).size() == 1; }));
	window.click(frequency, 2);
	window.type("5");
	window.key("Enter");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("parameters").at("frequency") == 5.0; }));

	// A choice parameter shows as a select.
	const std::string waveform = "#modulators-slots .modulator select[data-key=waveform]";
	REQUIRE(window.wait([&] { return window.elements(waveform).size() == 1; }));
	// A list leaves every parameter's name at least as much room as it takes itself (#3365).
	const double list = window.elements(waveform).at(0).at("box").at("width").get<double>();
	for (const Json& name : window.elements("#modulators-slots .modulator-parameter .parameter-name"))
	{
		INFO(name.value("text", std::string()));
		CHECK(name.at("box").at("width").get<double>() >= list - 1.0);
	}
	// Clicking the list may race with the panel's re-fill of it, so the press repeats while the selection hasn't
	// moved yet.
	REQUIRE(window.wait(
		[&]
		{
			window.click(waveform);
			if (window.elements(waveform)[0].value("value", std::string()) == "0")
				window.key("Down");
			return window.modulators(track).at(0).at("parameters").at("waveform") == 1.0;
		}));

	// Bypass Effect and the name.
	window.click("#modulators-slots .modulator-bypass");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("bypass") == true; }));
	window.click("#modulators-slots .modulator-name");
	window.key("Mod+A");
	window.key("Backspace");
	window.type("Wobble");
	window.key("Enter");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("name") == "Wobble"; }));

	// Duplicate and Remove in the Functions menu (p. 1065).
	window.click("#modulators-slots .modulator-functions");
	REQUIRE(window.wait([&] { return window.elements("#modulator-functions-menu menuitem").size() >= 2; }));
	window.click("#modulator-functions-menu menuitem[action=duplicate]");
	CHECK(window.wait([&] { return window.modulators(track).size() == 2; }));
	CHECK(window.modulators(track).at(1).at("parameters").at("frequency") == 5.0);
	CHECK(window.modulators(track).at(1).at("connections").empty());
	window.click("#modulators-slots .modulator[data-slot] .modulator-functions");
	window.click("#modulator-functions-menu menuitem[action=remove]");
	CHECK(window.wait([&] { return window.modulators(track).size() == 1; }));

	// Bypass All Modulators of Track and Remove All Modulators of Track (p. 1065). The one modulator left is
	// bypassed already, so set it back first: Bypass All then bypasses it.
	REQUIRE(window.wait(
		[&]
		{
			return window.elements("#modulators-slots .modulator").size() == 1 &&
				window.has("#modulators-bypass-all[checked]");
		}));
	window.call("modulator.set", {{"modulator", window.modulators(track).at(0).at("id")}, {"bypass", false}});
	REQUIRE(window.wait([&] { return !window.has("#modulators-bypass-all[checked]"); }));
	window.click("#modulators-bypass-all");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("bypass") == true; }));
	CHECK((window.hasClass("#modulators-bypass-all", "checked") ||
		window.elements("#modulators-bypass-all")[0].value("checked", false)));
	window.click("#modulators-remove-all");
	CHECK(window.wait([&] { return window.modulators(track).empty(); }));
	window.call("history.undo");
	CHECK(window.wait([&] { return window.modulators(track).size() == 1; }));
}

TEST_CASE("the Modulators tab follows the track selection unless Keep track pins it", "[ui]")
{
	Window window;
	const uint64_t first = window.addTrack("audio");
	const uint64_t second = window.addTrack("audio");
	window.select(first);
	window.openModulators();
	REQUIRE(window.wait([&] { return window.has("#modulators-slots .modulator-tile[data-type=macro]"); }));
	window.click("#modulators-slots .modulator-tile[data-type=macro]");
	REQUIRE(window.wait([&] { return window.modulators(first).size() == 1; }));

	// The selection moves: the panel follows it.
	window.select(second);
	CHECK(window.wait(
		[&] { return window.modulators(second).empty() && window.elements("#modulators-slots .modulator").empty(); }));
	window.select(first);
	CHECK(window.wait([&] { return window.elements("#modulators-slots .modulator").size() == 1; }));
	// Keep track pins the shown track: the selection moves but the panel doesn't.
	window.click("#modulators-keep");
	window.select(second);
	CHECK(window.wait([&] { return window.elements("#modulators-slots .modulator").size() == 1; }));
	// Another click unpins it, and it follows again.
	window.click("#modulators-keep");
	CHECK(window.wait([&] { return window.elements("#modulators-slots .modulator").empty(); }));
	window.select(first);
	CHECK(window.wait([&] { return window.elements("#modulators-slots .modulator").size() == 1; }));
	// The Activate Track select switches to another track.
	window.click("#modulators-track");
	window.key("Down");
	CHECK(window.wait([&] { return window.elements("#modulators-slots .modulator").empty(); }));
}

TEST_CASE("the Modulators tab shows nothing of a project that another one replaced", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	window.call("modulator.add", {{"track", track}, {"type", "macro"}});
	window.select(track);
	window.openModulators();
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .modulator").size() == 1; }));
	window.click("#modulators-keep"); // pinned
	REQUIRE(window.wait([&] { return window.hasClass("#modulators-keep", "checked"); }));

	window.call("project.new");
	CHECK(window.wait([&] { return window.elements("#modulators-slots .modulator").empty(); }));
	CHECK(!window.hasClass("#modulators-keep", "checked"));
	// The new project's track has the id of the old one's: its own modulators and destinations show.
	const uint64_t next = window.addTrack("audio");
	REQUIRE(next == track);
	window.call("modulator.add", {{"track", next}, {"type", "lfo"}});
	window.select(next);
	REQUIRE(window.wait(
		[&] { return window.elements("#modulators-slots .modulator valuefield[data-key=frequency]").size() == 1; }));
	window.addConnection("Volume");
	CHECK(window.wait([&] { return window.modulators(next).at(0).at("connections").size() == 1; }));
}

TEST_CASE("the Modulators tab lists the parameters of the track's new instrument", "[ui]")
{
	Window window;
	const Json added = window.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}}).at("track");
	const uint64_t track = added.at("id").get<uint64_t>();
	window.call("modulator.add", {{"track", track}, {"type", "macro"}});
	window.select(track);
	window.openModulators();
	const auto instrumentParameters = [&]
	{
		std::vector<std::string> names;
		const Json listed = window.call("parameter.list", {{"channel", added.at("channel")}}).at("parameters");
		for (const Json& parameter : listed)
			if (parameter.at("target").at("type") == "instrument")
				names.push_back(parameter.at("name").get<std::string>());
		return names;
	};
	const std::vector<std::string> before = instrumentParameters();
	REQUIRE(!before.empty());
	REQUIRE(window.listsDestination(before.front()));
	window.call("channel.set", {{"channel", added.at("channel")}, {"instrument", "sampler"}});
	std::vector<std::string> after = instrumentParameters();
	after.erase(std::remove_if(after.begin(), after.end(), [&](const std::string& name)
					{ return std::find(before.begin(), before.end(), name) != before.end(); }),
		after.end());
	REQUIRE(!after.empty());
	CHECK(window.listsDestination(after.front()));
}

TEST_CASE("the Modulators tab sets a modulator's connections and side-chain routing", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	const Json sourceAdded = window.call("track.add", {{"type", "audio"}}).at("track");
	const uint64_t sourceChannel = sourceAdded.at("channel").get<uint64_t>();
	window.select(track);
	window.openModulators();
	REQUIRE(window.wait([&] { return window.has("#modulators-slots .modulator-tile[data-type=envelopeFollower]"); }));
	window.click("#modulators-slots .modulator-tile[data-type=envelopeFollower]");
	REQUIRE(window.wait([&] { return window.modulators(track).size() == 1; }));
	const uint64_t follower = window.modulators(track).at(0).at("id").get<uint64_t>();

	// Add Connection connects the modulator to the destination chosen in its list (p. 1071).
	window.addConnection("Volume");
	REQUIRE(window.wait([&] { return window.modulators(track).at(0).at("connections").size() == 1; }));
	const Json connection = window.modulators(track).at(0).at("connections").at(0);
	CHECK(connection.at("depth") == 1.0);
	CHECK(connection.at("target") == Json{{"type", "volume"}});

	// Depth, polarity, bypass and remove of the connection (p. 1067). Each click waits until the slot shows the change
	// before it.
	const std::string depth = "#modulators-slots .modulator-connection valuefield[action=depth]";
	REQUIRE(window.wait([&] { return window.elements(depth).size() == 1; }));
	window.click(depth, 2);
	window.type("0.25");
	window.key("Enter");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("connections").at(0).at("depth") == 0.25; }));
	const std::string polarity = "#modulators-slots .modulator-connection button[action=polarity]";
	window.click(polarity);
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("connections").at(0).at("bipolar") == true; }));
	REQUIRE(window.wait([&] { return window.elements(polarity + "[checked]").size() == 1; }));
	const std::string bypass = "#modulators-slots .modulator-connection button[action=connectionBypass]";
	window.click(bypass);
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("connections").at(0).at("bypass") == true; }));
	REQUIRE(window.wait([&] { return window.elements(bypass + "[checked]").size() == 1; }));
	window.click("#modulators-slots .modulator-connection button[action=removeConnection]");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("connections").empty(); }));
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .modulator-connection").empty(); }));

	// The side-chain routing pane of an Envelope Follower (pp. 1075-1076): activate, choose the source, level, pre.
	const std::string toggle = "#modulators-slots .modulator-sidechain .sidechain-toggle";
	REQUIRE(window.wait([&] { return window.elements(toggle).size() == 1; }));
	window.click(toggle);
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("sideChain").size() == 1; }));
	CHECK(window.modulators(track).at(0).at("sideChain").at(0).at("channel") == sourceChannel);
	// A click changes the routing that the pane shows, so each one waits until the pane shows the one before.
	const std::string level = "#modulators-slots .modulator-sidechain valuefield[action=sidechainLevel]";
	REQUIRE(window.wait([&] { return window.elements(level).size() == 1; }));
	window.click(level, 2);
	window.type("-6");
	window.key("Enter");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("sideChain").at(0).at("level") == -6.0; }));
	const std::string pre = "#modulators-slots .modulator-sidechain button[action=sidechainPre]";
	window.click(pre);
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("sideChain").at(0).at("preFader") == true; }));
	REQUIRE(window.wait([&] { return window.elements(pre + "[checked]").size() == 1; }));
	// Another source adds as its own row, and one of them removes (a modulator can have eight, pp. 1075-1076).
	window.click("#modulators-slots .modulator-sidechain button[action=sidechainAdd]");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("sideChain").size() == 2; }));
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .sidechain-source").size() == 2; }));
	window.click("#modulators-slots .sidechain-source[data-index=\"1\"] button[action=sidechainRemove]");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("sideChain").size() == 1; }));
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .sidechain-source").size() == 1; }));
	window.click(toggle); // off again
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("sideChain").empty(); }));
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .sidechain-source").empty(); }));
	// On again: the source and its level come back, not lost (pp. 1075-1076).
	window.click(toggle);
	CHECK(window.wait(
		[&]
		{
			const Json sideChain = window.modulators(track).at(0).at("sideChain");
			return sideChain.size() == 1 && sideChain.at(0).at("channel") == sourceChannel &&
				sideChain.at(0).at("level") == -6.0 && sideChain.at(0).at("preFader") == true;
		}));
	(void)follower;
}

TEST_CASE("a connection shows its destination's own value, and takes another destination", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	const Json channel = window.find("tracks", track).at("channel");
	const uint64_t lfo =
		window.call("modulator.add", {{"track", track}, {"type", "lfo"}}).at("modulator").at("id").get<uint64_t>();
	const uint64_t macro =
		window.call("modulator.add", {{"track", track}, {"type", "macro"}}).at("modulator").at("id").get<uint64_t>();
	window.select(track);
	window.openModulators();
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .modulator").size() == 2; }));
	window.addConnection("Volume");
	const auto connections = [&](size_t modulator) { return window.modulators(track).at(modulator).at("connections"); };
	REQUIRE(window.wait([&] { return connections(0).size() == 1; }));

	// The fader's value before modulation (p. 1067), whichever client changes it, and set in the connection.
	const auto volume = [&]
	{
		return window.call("parameter.get", {{"channel", channel}, {"target", {{"type", "volume"}}}})
			.at("parameter")
			.at("value")
			.get<double>();
	};
	const std::string value = "#modulators-slots .modulator-connection valuefield[action=value]";
	REQUIRE(window.wait([&] { return window.elements(value).size() == 1; }));
	window.call("channel.set", {{"channel", channel}, {"volume", -12.0}});
	CHECK(window.wait([&] { return window.text(value + " .valuefield-text") == "-12.00 dB"; }));
	window.click(value, 2);
	window.type("-6");
	window.key("Enter");
	CHECK(window.wait([&] { return volume() == -6.0; }));

	// The range that the connection can move the value over (p. 1067): its own value with the connection's depth
	// and polarity, kept in the destination's own range, from the engine, which has it in modulator.list. For the
	// fader's volume the depth moves the linear gain and not the decibels, so these are fixed numbers and not the
	// panel's own arithmetic on them: with the project's top at 6 dB, a quarter of the range that plays from -6 dB
	// reaches 0 dB, where a quarter of the decibels would reach 6 dB.
	const std::string low = "#modulators-slots .modulator-connection valuefield[action=rangeLow]";
	const std::string high = "#modulators-slots .modulator-connection valuefield[action=rangeHigh]";
	const auto shownValue = [&](const std::string& selector)
	{
		const Json found = window.elements(selector);
		if (found.size() != 1)
			return std::nan("");
		const std::string shown = found[0].at("attributes").value("value", std::string());
		return shown.empty() ? std::nan("") : std::stod(shown);
	};
	// Depth 1 unipolar adds the whole range: from -6 dB up to the top the fader has, 6 dB.
	REQUIRE(window.wait([&] { return std::abs(shownValue(low) - -6.0) < 1e-2; }));
	CHECK(window.wait([&] { return std::abs(shownValue(high) - 6.0) < 1e-2; }));
	// A quarter of it reaches 0 dB, and follows the depth typed into its field.
	const std::string depth = "#modulators-slots .modulator-connection valuefield[action=depth]";
	window.click(depth, 2);
	window.type("0.25");
	window.key("Enter");
	REQUIRE(window.wait([&] { return std::abs(connections(0).at(0).at("depth").get<double>() - 0.25) < 1e-9; }));
	CHECK(window.wait([&] { return std::abs(shownValue(high)) < 1e-2; }));
	// Bipolar, the same quarter takes the gain down as far: about -52.5 dB, and not -43.5 dB.
	window.click("#modulators-slots .modulator-connection button[action=polarity]");
	REQUIRE(window.wait([&] { return connections(0).at(0).at("bipolar") == true; }));
	CHECK(window.wait([&] { return std::abs(shownValue(low) - -52.5) < 0.05; }));
	CHECK(std::abs(shownValue(high)) < 1e-2);
	// -12 dB with a tenth of the range reaches about -6.9 dB, not 3 dB.
	window.click("#modulators-slots .modulator-connection button[action=polarity]");
	REQUIRE(window.wait([&] { return connections(0).at(0).at("bipolar") == false; }));
	window.click(depth, 2);
	window.type("0.1");
	window.key("Enter");
	REQUIRE(window.wait([&] { return std::abs(connections(0).at(0).at("depth").get<double>() - 0.1) < 1e-9; }));
	window.call("channel.set", {{"channel", channel}, {"volume", -12.0}});
	REQUIRE(window.wait([&] { return std::abs(shownValue(low) - -12.0) < 1e-2; }));
	CHECK(window.wait([&] { return std::abs(shownValue(high) - -6.92) < 0.01; }));
	// A destination that isn't a gain has the depth move its value as it is: the pan's range is -1 to 1, so a tenth
	// of it moves -0.5 up to -0.3 and, bipolar, back down to -0.7.
	window.call("channel.set", {{"channel", channel}, {"pan", -0.5}});
	window.call(
		"modulator.setConnection", {{"connection", connections(0).at(0).at("id")}, {"target", {{"type", "pan"}}}});
	REQUIRE(window.wait([&] { return connections(0).at(0).at("target") == Json{{"type", "pan"}}; }));
	REQUIRE(window.wait([&] { return std::abs(shownValue(low) - -0.5) < 1e-2; }));
	CHECK(window.wait([&] { return std::abs(shownValue(high) - -0.3) < 1e-2; }));
	window.click("#modulators-slots .modulator-connection button[action=polarity]");
	REQUIRE(window.wait([&] { return connections(0).at(0).at("bipolar") == true; }));
	CHECK(window.wait([&] { return std::abs(shownValue(low) - -0.7) < 1e-2; }));
	CHECK(std::abs(shownValue(high) - -0.3) < 1e-2);

	// A click on its name lists the destinations, with the other modulators' parameters but not its own (p. 1072).
	const std::string target = "#modulators-slots .modulator-connection .connection-target";
	window.click(target);
	REQUIRE(window.wait([&] { return !window.destination("Macro Knob: Value").empty(); }));
	CHECK(window.destination("LFO: Frequency").empty());
	window.click(window.destination("Macro Knob: Value"));
	const Json knob = {{"type", "modulator"}, {"modulator", macro}, {"parameter", "value"}};
	CHECK(window.wait([&] { return connections(0).at(0).at("target") == knob; }));
	CHECK(window.wait([&] { return window.text(target) == "Macro Knob: Value"; }));
	REQUIRE(window.wait([&] { return window.elements(value).size() == 1; }));
	window.click(value, 2);
	window.type("0.5");
	window.key("Enter");
	CHECK(window.wait([&] { return window.modulators(track).at(1).at("parameters").at("value") == 0.5; }));

	// Learn Parameter: the parameter that is moved next becomes the destination.
	window.click(target);
	REQUIRE(window.wait([&] { return window.has("#modulator-destinations-menu.open"); }));
	window.click("#modulator-destinations-menu menuitem[action=learnDestination]");
	CHECK(window.wait([&] { return window.hasClass(target, "checked"); }));
	// Its name stays lit while a change by another client builds the slots anew.
	window.call("modulator.set", {{"modulator", macro}, {"name", "Knob"}});
	REQUIRE(window.wait([&] { return window.text(target) == "Knob: Value"; }));
	CHECK(window.hasClass(target, "checked"));
	window.call("channel.set", {{"channel", channel}, {"pan", 0.5}});
	CHECK(window.wait([&] { return connections(0).at(0).at("target") == Json{{"type", "pan"}}; }));
	CHECK(window.wait([&] { return !window.hasClass(target, "checked"); }));

	// Learn mode notices the channel strip's sections too (p. 1067).
	window.click(target);
	REQUIRE(window.wait([&] { return window.has("#modulator-destinations-menu.open"); }));
	window.click("#modulator-destinations-menu menuitem[action=learnDestination]");
	REQUIRE(window.wait([&] { return window.hasClass(target, "checked"); }));
	window.call("channel.set", {{"channel", channel}, {"pre", {{"gain", 4.0}}}});
	CHECK(window.wait([&] { return connections(0).at(0).at("target") == Json{{"type", "strip"}, {"parameter", 0}}; }));
	CHECK(window.wait([&] { return !window.hasClass(target, "checked"); }));

	// Add Connection has learn mode on at once, and another click cancels it (p. 1066).
	const std::string add =
		"#modulators-slots .modulator[data-id=\"" + std::to_string(macro) + "\"] .modulator-add-connection";
	window.click(add);
	CHECK(window.wait([&] { return window.hasClass(add, "checked"); }));
	window.key("Escape");
	REQUIRE(window.wait([&] { return !window.has("#modulator-destinations-menu.open"); }));
	window.click(add);
	CHECK(window.wait([&] { return !window.hasClass(add, "checked"); }));
	window.click(add);
	CHECK(window.wait([&] { return window.hasClass(add, "checked"); }));
	window.call("channel.set", {{"channel", channel}, {"volume", -3.0}});
	CHECK(window.wait([&] { return connections(1).size() == 1; }));
	CHECK(connections(1).at(0).at("target") == Json{{"type", "volume"}});
	CHECK(window.modulators(track).at(0).at("id") == lfo);
}

TEST_CASE("a connection's range comes with the list that follows its destination's late parameter", "[ui]")
{
	// Reference manual p. 1067: a project that loads with a connection to a hosted plug-in's parameter may have the
	// list before the plug-in has told its parameters, and the connection has no range. The panel reads the list
	// again when parameter.get answers while the connection has none, and the range's fields come then.
	Window window;
	LateParameters::g_reported = false;
	window.app.engine().setRenderPluginFactory(
		[](const std::string& plugin, uint32_t /*channels*/, plugin::Host& host) -> std::unique_ptr<plugin::Plugin>
		{
			if (plugin == "test:lateparameters")
				return std::make_unique<LateParameters>(host);
			return nullptr;
		});
	plugin::Descriptor described;
	described.id = "test:lateparameters";
	described.format = "test";
	described.formatId = "org.gnubase.test.lateparameters";
	described.name = "Late Parameters";
	described.vendor = "GNUbase";
	described.version = "1";
	described.features = {"audio-effect"};
	window.app.engine().pluginManager().noteLoaded({described.id, "", described.vendor}, described);
	const uint64_t track = window.addTrack("audio");
	const Json channel = window.find("tracks", track).at("channel");
	const uint64_t slot = window.call("plugin.insert", {{"channel", channel}, {"plugin", "test:lateparameters"}})
							  .at("slot")
							  .at("id")
							  .get<uint64_t>();
	// Its parameter comes later, so the connection is made while the plug-in has it, and the project is saved with
	// it: loading the project makes a plug-in whose list the host process has not reported yet.
	LateParameters::g_reported = true;
	const Json target = {{"type", "plugin"}, {"slot", slot}, {"parameter", LateParameters::g_level}};
	window.call("modulator.add",
		{{"track", track}, {"type", "lfo"}, {"connections", Json::array({{{"target", target}, {"depth", 0.5}}})}});
	const test::TempDir dir;
	const std::string path = (dir.path() / "Modulated.dawproject").u8string();
	window.call("project.save", {{"path", path}});
	REQUIRE(window.wait([&] { return std::filesystem::exists(std::filesystem::u8path(path)); }));
	LateParameters::g_reported = false;
	window.call("project.load", {{"path", path}});
	window.select(track);
	window.openModulators();
	const std::string value = "#modulators-slots .modulator-connection .connection-value";
	REQUIRE(window.wait([&] { return window.has(value); }));
	const std::string low = value + " valuefield[action=rangeLow]";
	const std::string high = value + " valuefield[action=rangeHigh]";
	// The parameter is not there yet, so the connection has no range, and neither does its own value.
	CHECK(window.elements(low).empty());
	CHECK(window.elements(value + " valuefield[action=value]").empty());
	// The plug-in reports its parameters, and the next undo step's parameter.get answers: the panel reads the list
	// again, which has the range the depth reaches from the value (p. 1067).
	LateParameters::g_reported = true;
	REQUIRE(window.wait(
		[&]
		{
			const Json parameters = window.call("parameter.list", {{"channel", channel}}).at("parameters");
			const bool listed = std::any_of(parameters.begin(), parameters.end(),
				[&target](const Json& each) { return each.at("target") == target; });
			return listed &&
				window.call("modulator.list", {{"track", track}}).at("modulators").at(0).at("connections").at(0).contains(
					"lowest");
		}));
	window.call("channel.set", {{"channel", channel}, {"volume", -3.0}});
	REQUIRE(window.wait([&] { return window.elements(low).size() == 1; }));
	CHECK(window.elements(high).size() == 1);
	// The own value with half of the range, 0 to 1, reaches 1.
	const auto shown = [&](const std::string& selector)
	{
		const Json found = window.elements(selector);
		REQUIRE(found.size() == 1);
		return std::stod(found[0].at("attributes").at("value").get<std::string>());
	};
	CHECK(std::abs(shown(low) - 0.5) < 1e-6);
	CHECK(std::abs(shown(high) - 1.0) < 1e-6);
}

TEST_CASE("the Functions menu replaces and moves a modulator and copies its settings", "[ui]")
{
	// Reference manual pp. 1065-1066.
	Window window;
	const uint64_t track = window.addTrack("audio");
	for (const char* name : {"One", "Two", "Three"})
		window.call("modulator.add", {{"track", track}, {"type", "lfo"}, {"name", name}});
	window.call("modulator.set",
		{{"modulator", window.modulators(track).at(0).at("id")}, {"parameters", {{"frequency", 7.0}}}});
	window.select(track);
	window.openModulators();
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .modulator").size() == 3; }));

	window.openFunctions();
	window.click("#modulator-functions-menu menuitem[action=copySettings]");
	window.openFunctions("move");
	const std::string third = "#modulator-functions-menu menuitem[action=move][data-index=\"2\"]";
	CHECK(window.text(third) == "Slot 3 : Three");
	window.click(third);
	const auto names = [&]
	{
		std::vector<std::string> list;
		for (const Json& each : window.modulators(track))
			list.push_back(each.at("name").get<std::string>());
		return list;
	};
	REQUIRE(window.wait([&] { return names() == std::vector<std::string>{"Two", "Three", "One"}; }));
	REQUIRE(window.wait(
		[&]
		{
			const Json fields = window.elements("#modulators-slots .modulator-name");
			return !fields.empty() && fields.at(0).at("attributes").value("value", std::string()) == "Two";
		}));
	window.openFunctions();
	window.click("#modulator-functions-menu menuitem[action=pasteSettings]");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("parameters").at("frequency") == 7.0; }));
	CHECK(names().at(0) == "Two");

	// Replace by removes the modulator with its settings and connections and adds one of the type in its place, in one
	// undo step. Pasting needs the same type.
	window.call("modulator.connect",
		{{"modulator", window.modulators(track).at(0).at("id")}, {"target", {{"type", "volume"}}}, {"depth", 0.5}});
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .modulator-connection").size() == 1; }));
	const Json position = window.call("history.get").at("position");
	window.openFunctions("replace");
	window.click("#modulator-functions-menu menuitem[action=replace][data-type=macro]");
	REQUIRE(window.wait([&] { return window.modulators(track).at(0).at("type") == "macro"; }));
	CHECK(names() == std::vector<std::string>{"Macro Knob", "Three", "One"});
	CHECK(window.modulators(track).at(0).at("connections").empty());
	CHECK(window.call("history.get").at("position").get<int>() == position.get<int>() + 1);
	REQUIRE(window.wait([&] { return window.has("#modulators-slots .modulator valuefield[data-key=value]"); }));
	window.openFunctions();
	CHECK(window.elements("#modulator-functions-menu menuitem[action=pasteSettings]")
			.at(0)
			.at("attributes")
			.contains("disabled"));
}

TEST_CASE("a modulator drags to another slot with its connections and out of the panel, which removes it", "[ui]")
{
	// Reference manual pp. 1072 and 1077: the modulators are dragged to change their order in the signal chain, their
	// connections staying, and dragging one out of the tab or the window removes it. Every step waits for the names the
	// panel's slots show, so that a drag by slot number takes the modulator that the panel shows there.
	Window window;
	const uint64_t track = window.addTrack("audio");
	for (const char* name : {"One", "Two", "Three"})
		window.call("modulator.add", {{"track", track}, {"type", "lfo"}, {"name", name}});
	const auto connections = [&](size_t which) { return window.modulators(track).at(which).at("connections").size(); };
	window.call("modulator.connect",
		{{"modulator", window.modulators(track).at(0).at("id")}, {"target", {{"type", "pan"}}}, {"depth", 0.5}});
	window.select(track);
	window.openModulators();
	REQUIRE(window.wait([&] { return window.slotNames() == std::vector<std::string>{"One", "Two", "Three"}; }));

	// Dragging the first modulator's type label onto the third slot moves it there.
	window.drag("#modulators-slots .modulator[data-slot=\"0\"] .modulator-grip",
		"#modulators-slots .modulator-slot[data-slot=\"2\"]");
	REQUIRE(window.wait([&] { return window.slotNames() == std::vector<std::string>{"Two", "Three", "One"}; }));
	// Its connection came along, and it is one undo step.
	CHECK(connections(2) == 1);
	window.call("history.undo");
	REQUIRE(window.wait([&] { return window.slotNames() == std::vector<std::string>{"One", "Two", "Three"}; }));
	window.call("history.redo");
	REQUIRE(window.wait([&] { return window.slotNames() == std::vector<std::string>{"Two", "Three", "One"}; }));

	// A drop on an empty slot behind the last modulator leaves it where it is, and takes no undo step.
	const int position = window.call("history.get").at("position").get<int>();
	window.drag("#modulators-slots .modulator[data-slot=\"2\"] .modulator-grip",
		"#modulators-slots .modulator-slot[data-slot=\"6\"]");
	window.step();
	CHECK(window.slotNames() == std::vector<std::string>{"Two", "Three", "One"});
	CHECK(window.call("history.get").at("position") == position);

	// The header's own name field keeps the mouse: a drag that starts in it changes nothing.
	window.drag("#modulators-slots .modulator[data-slot=\"0\"] .modulator-name",
		"#modulators-slots .modulator-slot[data-slot=\"1\"]");
	window.step();
	CHECK(window.slotNames() == std::vector<std::string>{"Two", "Three", "One"});

	// Dragging a modulator out of the panel removes it with its connections (p. 1077).
	window.drag("#modulators-slots .modulator[data-slot=\"2\"] .modulator-grip", "#track-list");
	REQUIRE(window.wait([&] { return window.slotNames() == std::vector<std::string>{"Two", "Three"}; }));
	// A drop onto the panel itself, which is no slot, leaves everything as it is.
	window.drag("#modulators-slots .modulator[data-slot=\"0\"] .modulator-grip", "#modulators-keep");
	window.step();
	CHECK(window.slotNames() == std::vector<std::string>{"Two", "Three"});
	window.call("history.undo");
	REQUIRE(window.wait([&] { return window.slotNames() == std::vector<std::string>{"Two", "Three", "One"}; }));
}

TEST_CASE("the Modulators toolbar reads and writes automation, and a side-chain source shows its channel", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	const uint64_t source = window.addTrack("group");
	const Json sourceChannel = window.find("tracks", source).at("channel");
	window.call("automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}});
	window.call("modulator.add",
		{{"track", track}, {"type", "envelopeFollower"},
			{"sideChain", Json::array({Json{{"channel", sourceChannel}}})}});
	window.select(track);
	window.openModulators();

	// Read and Write Automation of the track (pp. 1064-1065).
	const auto lane = [&](const char* flag) { return window.call("automationLane.list").at("lanes").at(0).at(flag); };
	const auto writes = [&] { return window.find("tracks", track).value("writeAutomation", false); };
	REQUIRE(window.wait([&] { return window.hasClass("#modulators-read", "checked"); }));
	window.click("#modulators-read");
	CHECK(window.wait([&] { return lane("read") == false; }));
	CHECK(window.wait([&] { return !window.hasClass("#modulators-read", "checked"); }));
	window.click("#modulators-write");
	CHECK(window.wait(writes));
	CHECK(window.wait([&] { return window.hasClass("#modulators-write", "checked"); }));

	// The source's type and meter, and Edit Channel Settings (p. 1076).
	const std::string row = "#modulators-slots .sidechain-source ";
	REQUIRE(window.wait([&] { return window.elements(row).size() == 1; }));
	CHECK(window.wait([&] { return window.text(row + ".sidechain-type") == "group"; }));
	CHECK(window.wait(
		[&] { return window.elements(row + ".sidechain-meter").at(0).at("attributes").contains("value"); }));
	window.click(row + "button[action=sidechainEdit]");
	CHECK(window.wait([&] { return window.app.appUi().channelSettings() != nullptr; }));
	CHECK(window.app.appUi().channelSettings()->track() == source);
}

TEST_CASE("a side-chain change right after another one keeps it", "[ui]")
{
	test::CommandHolds holds; // declared before the window: its engine's command thread waits in hold()
	Window window;
	const test::ReleaseHolds releaseHolds{holds};
	window.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	const uint64_t track = window.addTrack("audio");
	const Json source = window.call("track.add", {{"type", "audio"}}).at("track").at("channel");
	const Json modulator =
		window.call("modulator.add", {{"track", track}, {"type", "envelopeFollower"}}).at("modulator").at("id");
	window.call("modulator.set", {{"modulator", modulator}, {"sideChain", Json::array({Json{{"channel", source}}})}});
	window.select(track);
	window.openModulators();
	const std::string row = "#modulators-slots .sidechain-source ";
	ui::Automation& automation = window.app.ui();
	engine::Client holder(window.app.engine(), "holder");
	// The engine answers the level's change only after Pre was clicked.
	const auto change = [&](std::optional<ui::WindowId> view, size_t hold, const std::string& level)
	{
		REQUIRE(window.wait([&] { return automation.dom(view, row, 0).at("elements").size() == 1; }));
		holder.send("test.hold");
		REQUIRE(holds.waitEntered(hold));
		automation.click(
			view, {row + "valuefield[action=sidechainLevel]", 0, std::nullopt}, ui::MouseButton::Left, 2, {});
		window.step();
		automation.text(view, level);
		automation.key(view, "Enter");
		automation.click(view, {row + "button[action=sidechainPre]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		window.step();
		holds.release(hold);
	};
	const auto shown = [&] { return window.modulators(track).at(0).at("sideChain").at(0); };
	change(std::nullopt, 1, "-6");
	REQUIRE(window.wait([&] { return shown().at("preFader") == true; }));
	CHECK(shown().at("level") == -6.0);

	// The same in the modulator's control panel.
	REQUIRE(window.wait([&] { return window.has(row + "button[action=sidechainPre][checked]"); }));
	window.openFunctions();
	window.click("#modulator-functions-menu menuitem[action=openPanel]");
	std::optional<ui::WindowId> panel;
	REQUIRE(window.wait(
		[&]
		{
			for (const ui::Window* each : window.app.shell().windows())
				if (!automation.dom(each->id(), "#modulator-panel", 0).at("elements").empty())
					panel = each->id();
			return panel.has_value();
		}));
	change(panel, 2, "-3");
	REQUIRE(window.wait([&] { return shown().at("preFader") == false; }));
	CHECK(shown().at("level") == -3.0);
}

TEST_CASE("the Modulators tab saves, loads and defaults modulator presets", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	window.select(track);
	window.openModulators();
	REQUIRE(window.wait([&] { return window.has("#modulators-slots .modulator-tile[data-type=lfo]"); }));
	window.click("#modulators-slots .modulator-tile[data-type=lfo]");
	REQUIRE(window.wait([&] { return window.modulators(track).size() == 1; }));
	const std::string frequency = "#modulators-slots .modulator valuefield[data-key=frequency]";
	REQUIRE(window.wait([&] { return window.elements(frequency).size() == 1; }));
	window.click(frequency, 2);
	window.type("7.5");
	window.key("Enter");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("parameters").at("frequency") == 7.5; }));

	// Functions > Save Preset: the name field in the toolbar, Enter saves (pp. 1066, 1074).
	window.click("#modulators-slots .modulator-functions");
	REQUIRE(window.wait(
		[&] { return window.elements("#modulator-functions-menu menuitem[action=savePreset]").size() == 1; }));
	window.click("#modulator-functions-menu menuitem[action=savePreset]");
	REQUIRE(window.wait([&] { return window.hasClass(".modulator-save-preset", "shown"); }));
	window.click("#modulator-preset-name");
	window.type("Fast");
	window.key("Enter");
	CHECK(window.wait(
		[&]
		{
			const Json presets = window.call("modulator.presets", {{"type", "lfo"}}).at("presets");
			return presets.size() == 1 && presets.at(0).at("name") == "Fast";
		}));

	// The menu now lists the preset under Load Preset; loading it applies the settings.
	window.call("modulator.set",
		{{"modulator", window.modulators(track).at(0).at("id")}, {"parameters", {{"frequency", 1.0}}}});
	// The menu is built when Functions opens, so open it until the saved preset's list has arrived.
	REQUIRE(window.wait(
		[&]
		{
			window.click("#modulators-slots .modulator-functions");
			return window.elements("#modulator-functions-menu menuitem[action=loadPreset]").size() == 1;
		}));
	window.click("#modulator-functions-menu menuitem[action=loadPreset]");
	CHECK(window.wait([&] { return window.modulators(track).at(0).at("parameters").at("frequency") == 7.5; }));

	// Save as Default Preset: a new modulator of the type starts with it (p. 1075).
	window.click("#modulators-slots .modulator-functions");
	REQUIRE(window.wait(
		[&] { return window.elements("#modulator-functions-menu menuitem[action=saveDefaultPreset]").size() == 1; }));
	window.click("#modulator-functions-menu menuitem[action=saveDefaultPreset]");
	window.click("#modulator-preset-name");
	window.type("Fast");
	window.key("Enter");
	CHECK(window.wait([&] { return window.call("modulator.defaultPresets").at("defaults").size() == 1; }));
	REQUIRE(window.wait([&]
		{ return window.has("#modulators-slots .modulator-slot[data-slot=\"1\"] .modulator-tile[data-type=lfo]"); }));
	window.click("#modulators-slots .modulator-slot[data-slot=\"1\"] .modulator-tile[data-type=lfo]");
	CHECK(window.wait([&] { return window.modulators(track).size() == 2; }));
	CHECK(window.modulators(track).at(1).at("parameters").at("frequency") == 7.5);
}

TEST_CASE("a modulator's Functions menu and control panel switch and apply its A/B settings", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	const uint64_t lfo =
		window.call("modulator.add", {{"track", track}, {"type", "lfo"}, {"parameters", {{"frequency", 4.5}}}})
			.at("modulator")
			.at("id")
			.get<uint64_t>();
	window.select(track);
	window.openModulators();
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .modulator").size() == 1; }));
	const auto modulator = [&] { return window.modulators(track).at(0); };
	CHECK(modulator().at("settingsB") == false);

	// Functions > Switch to B Setting: the first switch copies A into B and makes B active (p. 1066).
	window.openFunctions();
	REQUIRE(
		window.wait([&] { return window.elements("#modulator-functions-menu menuitem[action=compare]").size() == 1; }));
	CHECK(window.text("#modulator-functions-menu menuitem[action=compare]") == "Switch to B Setting");
	CHECK(!window.elements("#modulator-functions-menu menuitem[action=applyCompare]").empty());
	window.click("#modulator-functions-menu menuitem[action=compare]");
	CHECK(window.wait([&] { return modulator().at("settingsB") == true; }));
	CHECK(modulator().at("parameters").at("frequency") == 4.5);

	// Change the active bank B, then switch back to A in the menu, now Switch to A Setting.
	const std::string frequency = "#modulators-slots .modulator valuefield[data-key=frequency]";
	REQUIRE(window.wait([&] { return window.elements(frequency).size() == 1; }));
	window.click(frequency, 2);
	window.type("9");
	window.key("Enter");
	CHECK(window.wait([&] { return modulator().at("parameters").at("frequency") == 9.0; }));
	window.openFunctions();
	REQUIRE(
		window.wait([&] { return window.elements("#modulator-functions-menu menuitem[action=compare]").size() == 1; }));
	CHECK(window.text("#modulator-functions-menu menuitem[action=compare]") == "Switch to A Setting");
	window.click("#modulator-functions-menu menuitem[action=compare]");
	CHECK(window.wait([&] { return modulator().at("settingsB") == false; }));
	CHECK(window.wait([&] { return modulator().at("parameters").at("frequency") == 4.5; }));

	// Apply Current Settings to A and B copies A's value to B (p. 1066).
	window.openFunctions();
	window.click("#modulator-functions-menu menuitem[action=applyCompare]");
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .modulator").size() == 1; }));
	window.openFunctions();
	window.click("#modulator-functions-menu menuitem[action=compare]");
	CHECK(window.wait([&] { return modulator().at("settingsB") == true; }));
	CHECK(modulator().at("parameters").at("frequency") == 4.5);
	window.openFunctions();
	window.click("#modulator-functions-menu menuitem[action=openPanel]");
	std::optional<ui::WindowId> panel;
	REQUIRE(window.wait(
		[&]
		{
			for (const ui::Window* each : window.app.shell().windows())
				if (!window.app.ui().dom(each->id(), "#modulator-panel", 0).at("elements").empty())
					panel = each->id();
			return panel.has_value();
		}));

	// The control panel's toolbar switches and applies A/B settings as well (p. 1069).
	const auto panelText = [&](const std::string& selector)
	{
		const Json found = window.app.ui().dom(panel, selector, 0).at("elements");
		return found.size() == 1 ? found[0].value("text", std::string()) : std::string();
	};
	// The buttons carry the settings' short names, as the effects' panels do, their long texts in their tooltips: the
	// switch names the bank that is active, and the apply button the other one, which the settings are copied to.
	REQUIRE(window.wait([&] { return panelText("#modulator-switch-setting") == "B"; }));
	CHECK(panelText("#modulator-apply-compare") == "B→A");
	CHECK(window.app.ui()
			  .dom(panel, "#modulator-switch-setting", 0)
			  .at("elements")
			  .at(0)
			  .at("attributes")
			  .value("title", std::string()) == "Switches the modulator between its A and B settings");
	const auto clickPanel = [&](const std::string& selector)
	{
		window.app.ui().click(panel, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		window.step();
	};
	clickPanel("#modulator-switch-setting");
	CHECK(window.wait([&] { return modulator().at("settingsB") == false; }));
	CHECK(window.wait([&] { return panelText("#modulator-switch-setting") == "A"; }));
	CHECK(panelText("#modulator-apply-compare") == "A→B");
	window.call("modulator.set", {{"modulator", lfo}, {"parameters", {{"frequency", 6.5}}}});
	clickPanel("#modulator-apply-compare");
	REQUIRE(window.wait([&] { return modulator().at("parameters").at("frequency") == 6.5; }));
	clickPanel("#modulator-switch-setting");
	CHECK(window.wait([&] { return modulator().at("settingsB") == true; }));
	CHECK(window.wait([&] { return modulator().at("parameters").at("frequency") == 6.5; }));
}

TEST_CASE("a control panel's toolbar ends inside its window, also with pseudo-localized texts", "[ui]")
{
	// Reference manual p. 1069: a control panel's window is 440 dp wide and its toolbar doesn't wrap, so the two
	// automation buttons, the A/B settings', the two programs', the preset browser and the indicator have to fit it.
	// The tests' dp ratio of 0.5 hides an overflow, so this one is 1, and the pseudo language makes the texts longer.
	const bool pseudo = GENERATE(false, true);
	INFO((pseudo ? "pseudo-localized" : "English"));
	Window window(midi::makeBackends(), pseudo, 1.0F);
	const uint64_t track = window.addTrack("audio");
	window.call("modulator.add", {{"track", track}, {"type", "lfo"}});
	window.select(track);
	window.openModulators();
	const ui::WindowId panel = window.openPanel();
	REQUIRE(window.wait([&] { return window.panelHas(panel, "#modulator-preset-browser-button"); }));
	// The panel's window in dp, and the box of each of the toolbar's buttons, of which the last ends inside it.
	float width = 0.0F;
	for (const ui::Window* each : window.app.shell().windows())
		if (each->id() == panel)
			width = static_cast<float>(each->pixelSize().width) / each->dpRatio();
	REQUIRE(width > 0.0F);
	CHECK(width == 440.0F);
	const auto right = [](const Json& button)
	{ return button.at("box").at("x").get<float>() + button.at("box").at("width").get<float>(); };
	size_t shown = 0;
	for (const Json& button : window.panelElements(panel, "#modulator-panel .modulators-toolbar button"))
	{
		if (!button.value("visible", false))
			continue;
		INFO(button.value("id", std::string()) << " ends at " << right(button) << " dp in a window of " << width);
		CHECK(right(button) <= width);
		++shown;
	}
	CHECK(shown >= 7); // the two automation buttons, the two A/B settings, the two programs and the browser
	// The last of them, the preset browser's, ends inside the window (p. 1069).
	const Json browser = window.panelElements(panel, "#modulator-preset-browser-button");
	REQUIRE(browser.size() == 1);
	CHECK(right(browser.at(0)) <= width);
}

TEST_CASE("a modulator's control panel steps through its type's presets and lists them in its browser", "[ui]")
{
	// Reference manual p. 1069: Load previous Program, Load next Program and the preset browser of a control panel.
	Window window;
	const uint64_t track = window.addTrack("audio");
	const uint64_t lfo =
		window.call("modulator.add", {{"track", track}, {"type", "lfo"}}).at("modulator").at("id").get<uint64_t>();
	// Two presets of the type, which the programs step through.
	for (const auto& [name, frequency] : {std::pair<const char*, double>{"Bright", 6.0}, {"Dark", 2.0}})
	{
		window.call("modulator.set", {{"modulator", lfo}, {"parameters", {{"frequency", frequency}}}});
		window.call("modulator.savePreset", {{"modulator", lfo}, {"name", name}});
	}
	window.call("modulator.set", {{"modulator", lfo}, {"parameters", {{"frequency", 4.0}}}});
	window.select(track);
	window.openModulators();
	const ui::WindowId panel = window.openPanel();
	// What the panel shows of the frequency, which the programs change (every wait is on the element, not the engine).
	const std::string frequency = "#modulator-panel valuefield[data-key=frequency] .valuefield-text";
	REQUIRE(window.wait([&] { return window.panelText(panel, frequency) == "4.00 Hz"; }));

	// Load next Program starts with the first preset, and Load previous Program goes back around to the last one.
	window.clickIn(panel, "#modulator-next-program");
	CHECK(window.wait([&] { return window.panelText(panel, frequency) == "6.00 Hz"; }));
	window.clickIn(panel, "#modulator-next-program");
	CHECK(window.wait([&] { return window.panelText(panel, frequency) == "2.00 Hz"; }));
	window.clickIn(panel, "#modulator-next-program");
	CHECK(window.wait([&] { return window.panelText(panel, frequency) == "6.00 Hz"; }));
	window.clickIn(panel, "#modulator-previous-program");
	CHECK(window.wait([&] { return window.panelText(panel, frequency) == "2.00 Hz"; }));

	// The preset browser lists the type's presets, and a click loads one.
	const auto rows = [&] { return window.panelElements(panel, "#modulator-preset-browser .modulator-preset"); };
	window.clickIn(panel, "#modulator-preset-browser-button");
	REQUIRE(window.wait([&] { return window.panelHas(panel, "#modulator-preset-browser.open"); }));
	REQUIRE(window.wait([&] { return rows().size() == 2; }));
	CHECK(rows().at(0).value("text", std::string()) == "Bright");
	CHECK(rows().at(1).value("text", std::string()) == "Dark");
	window.clickIn(panel, "#modulator-preset-browser .modulator-preset");
	CHECK(window.wait([&] { return window.panelText(panel, frequency) == "6.00 Hz"; }));
	// Loading closes the browser, and Close closes it without a change.
	CHECK(window.wait([&] { return !window.panelHas(panel, "#modulator-preset-browser.open"); }));
	window.clickIn(panel, "#modulator-preset-browser-button");
	REQUIRE(window.wait([&] { return rows().size() == 2; }));
	window.clickIn(panel, "#modulator-preset-browser button[action=closePresetBrowser]");
	CHECK(window.wait([&] { return !window.panelHas(panel, "#modulator-preset-browser.open"); }));
	CHECK(window.panelText(panel, frequency) == "6.00 Hz");

	// A program that loads a preset reads the type's lists again (Load next Program, p. 1069), and the browser that is
	// open lists them once they arrive: it neither stays empty nor says that the type has no presets. The program is
	// the engine's here, since the browser covers the toolbar's buttons.
	window.clickIn(panel, "#modulator-preset-browser-button");
	REQUIRE(window.wait([&] { return rows().size() == 2; }));
	window.call("modulator.stepPreset", {{"modulator", lfo}, {"direction", 1}});
	REQUIRE(window.wait([&] { return window.panelText(panel, frequency) == "2.00 Hz"; }));
	REQUIRE(window.wait([&] { return rows().size() == 2; }));
	CHECK(window.panelElements(panel, "#modulator-preset-browser .modulator-presets-none").empty());
}

TEST_CASE("a control panel's event received indicator lights at the notes that reach its modulator", "[ui]")
{
	// Reference manual p. 1069: the indicator lights at note-ons and controllers of the track that triggers the
	// modulator, or of the modulator's own instrument track, and not at those of an audio track's own MIDI input,
	// which reaches no modulator (meter.get's midiActivity, MidiActivityLights).
	Window window;
	window.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json synth = window.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	const uint64_t instrument = synth.at("track").at("id").get<uint64_t>();
	const Json instrumentChannel = synth.at("channel").at("id");
	const uint64_t modulator =
		window.call("modulator.add", {{"track", instrument}, {"type", "lfo"}}).at("modulator").at("id").get<uint64_t>();
	window.select(instrument);
	window.openModulators();
	const ui::WindowId panel = window.openPanel();
	REQUIRE(window.wait([&] { return window.panelHas(panel, "#modulator-received"); }));
	const auto lit = [&] { return window.panelHas(panel, "#modulator-received.lit"); };
	// It shows the MIDI activity of the instrument track's channel, which its modulator plays next to.
	const auto channel = [&]
	{
		const Json shown = window.panelElements(panel, "#modulator-received");
		return shown.size() == 1 ? shown.at(0).at("attributes").value("channel", std::string()) : std::string();
	};
	CHECK(channel() == std::to_string(instrumentChannel.get<uint64_t>()));

	const auto play = [&](const Json& on, const std::vector<int>& bytes)
	{
		window.call("midi.inject", {{"channel", on}, {"messages", {{{"position", 0}, {"bytes", bytes}}}}});
		window.call("audio.render", {{"frames", 64}});
	};
	CHECK_FALSE(lit());
	play(instrumentChannel, {0x80, 60, 0}); // a note-off doesn't light it
	window.step();
	CHECK_FALSE(lit());
	play(instrumentChannel, {0x90, 60, 100});
	REQUIRE(window.wait([&] { return lit(); }));
	window.call("audio.render", {{"frames", 4800}}); // 100 ms of audio later
	REQUIRE(window.wait([&] { return !lit(); }));
	play(instrumentChannel, {0xB0, 1, 64}); // a controller lights it too
	REQUIRE(window.wait([&] { return lit(); }));
	window.call("audio.render", {{"frames", 4800}});
	REQUIRE(window.wait([&] { return !lit(); }));

	// A trigger track is the one whose notes reach the modulator then, a MIDI track: the instrument track's own
	// notes don't light it any more, and its notes do.
	const Json midi = window.call("track.add", {{"type", "midi"}});
	const uint64_t trigger = midi.at("track").at("id").get<uint64_t>();
	const Json triggerChannel = midi.at("channel").at("id");
	window.call("modulator.set", {{"modulator", modulator}, {"trigger", trigger}});
	REQUIRE(window.wait([&] { return channel() == std::to_string(triggerChannel.get<uint64_t>()); }));
	play(instrumentChannel, {0x90, 62, 100});
	window.step();
	CHECK_FALSE(lit());
	play(triggerChannel, {0x90, 64, 100});
	REQUIRE(window.wait([&] { return lit(); }));
	window.call("audio.render", {{"frames", 4800}});
	REQUIRE(window.wait([&] { return !lit(); }));

	// An audio track has no instrument whose MIDI the modulator receives, so its control panel lights nothing.
	const uint64_t audio = window.addTrack("audio");
	window.call("modulator.add", {{"track", audio}, {"type", "lfo"}});
	window.select(audio);
	REQUIRE(window.wait([&] { return window.slotNames().size() == 1; }));
	const ui::WindowId other = window.openPanel(panel);
	REQUIRE(window.wait([&] { return window.panelHas(other, "#modulator-received"); }));
	CHECK(window.panelElements(other, "#modulator-received").at(0).at("attributes").value("channel", std::string()) ==
		"0");
	CHECK_FALSE(window.panelHas(other, "#modulator-received.lit"));
}

TEST_CASE("the Modulators window opens in a window of its own", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	window.select(track);
	window.openModulators();
	CHECK(window.app.appUi().docking().windowOf("modulators") == nullptr);
	window.app.keys().run("window.modulatorsWindow", Json::object(), window.app.main(), nullptr);
	CHECK(window.wait([&] { return window.app.appUi().docking().windowOf("modulators") != nullptr; }));
	// The panel still shows the track's modulators there.
	const ui::WindowId floating = window.app.appUi().docking().windowOf("modulators")->id();
	REQUIRE(window.wait(
		[&]
		{
			return !window.app.ui()
						.dom(floating, "#modulators-slots .modulator-tile[data-type=macro]", 0)
						.at("elements")
						.empty();
		}));
	window.clickIn(floating, "#modulators-slots .modulator-tile[data-type=macro]");
	CHECK(window.wait([&] { return window.modulators(track).size() == 1; }));
	// Open in Lower Zone closes it, and the tab's button opens it again (pp. 1065, 1068).
	window.clickIn(floating, "#modulators-window");
	CHECK(window.wait([&] { return window.app.appUi().docking().windowOf("modulators") == nullptr; }));
	REQUIRE(window.wait([&] { return window.has("#modulators-window"); }));
	window.click("#modulators-window");
	CHECK(window.wait([&] { return window.app.appUi().docking().windowOf("modulators") != nullptr; }));
}
TEST_CASE("a modulator's waveform display shows what it plays and edits steps and a shaper's envelope", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	window.select(track);
	window.openModulators();
	// A Step Modulator shows its steps, a quarter of the width each for four of them (p. 1053).
	REQUIRE(window.wait([&] { return window.has("#modulators-slots .modulator-tile[data-type=step]"); }));
	window.click("#modulators-slots .modulator-tile[data-type=step]");
	REQUIRE(window.wait([&] { return window.modulators(track).size() == 1; }));
	const uint64_t step = window.modulators(track).at(0).at("id").get<uint64_t>();
	window.call("modulator.set", {{"modulator", step}, {"parameters", {{"numberOfSteps", 4}}}});
	const std::string graph = "#modulators-slots .modulator-graph";
	REQUIRE(window.wait(
		[&]
		{
			return window.has(graph) && window.elements(graph + " .modulator-node").size() == 4 &&
				window.modulators(track).at(0).at("waveform").size() == 64;
		}));
	const auto boxOf = [&] { return window.elements(graph).at(0).at("box"); };
	const auto at = [&](double across, double up)
	{
		const Json box = boxOf();
		const double width = box.at("width").get<double>();
		const double height = box.at("height").get<double>();
		return ui::Point{static_cast<int>(std::lround(box.at("x").get<double>() + (across * width))),
			static_cast<int>(std::lround(box.at("y").get<double>() + ((1.0 - up) * height)))};
	};
	// The display keeps its height (48 dp, 24 px here) inside the slot, however tall the slot's contents are: one that
	// shrank away has no level per pixel, and every value below would pass.
	const double height = boxOf().at("height").get<double>();
	REQUIRE(height >= 24.0);
	const double perPixel = 1.0 / height;
	// A click, and a press with its moves and letting go, which is one gesture (p. 1054).
	const auto press = [&](ui::Point point, int count, const std::vector<std::string>& modifiers = {})
	{
		window.app.ui().click(std::nullopt, {"", 0, point}, ui::MouseButton::Left, count, modifiers);
		window.step();
	};
	const auto hold = [&](ui::Point point, const std::vector<std::string>& modifiers = {})
	{
		window.app.ui().press(std::nullopt, {"", 0, point}, ui::MouseButton::Left, modifiers);
		window.step();
	};
	const auto moveTo = [&](ui::Point point, const std::vector<std::string>& modifiers = {})
	{
		window.app.ui().move(std::nullopt, {"", 0, point}, modifiers);
		window.step();
	};
	const auto letGo = [&](ui::Point point, const std::vector<std::string>& modifiers = {})
	{
		window.app.ui().release(std::nullopt, {"", 0, point}, ui::MouseButton::Left, modifiers);
		window.step();
	};
	const auto settings = [&] { return window.modulators(track).at(0).at("parameters"); };
	const auto is = [&](const Json& parameters, const char* key, double value)
	{ return std::abs(parameters.at(key).get<double>() - value) < (3.0 * perPixel); };
	const auto settles = [&](const std::function<bool(const Json&)>& settled)
	{ return window.wait([&] { return settled(settings()); }); };
	const auto position = [&] { return window.call("history.get").at("position").get<int>(); };

	// A click sets a step's level, which is one undo step.
	const int clicked = position();
	press(at(0.125, 0.75), 1);
	REQUIRE(settles([&](const Json& p) { return is(p, "step1", 0.75); }));
	REQUIRE(window.wait([&] { return position() == clicked + 1; }));

	// A drag of several moves sets it too, and is one undo step.
	const int dragged = position();
	hold(at(0.125, 0.25));
	moveTo(at(0.125, 0.4));
	moveTo(at(0.125, 0.6));
	moveTo(at(0.125, 0.5));
	letGo(at(0.125, 0.5));
	REQUIRE(settles([&](const Json& p) { return is(p, "step1", 0.5); }));
	REQUIRE(window.wait([&] { return position() == dragged + 1; }));

	// Ctrl-click resets a step, and with Shift all of them (p. 1054).
	press(at(0.125, 0.75), 1, {"ctrl"});
	REQUIRE(settles([&](const Json& p) { return p.at("step1") == 0.0; }));
	press(at(0.625, 0.5), 1);
	REQUIRE(settles([&](const Json& p) { return is(p, "step3", 0.5); }));
	press(at(0.625, 0.5), 1, {"ctrl", "shift"});
	REQUIRE(settles([&](const Json& p)
		{ return p.at("step1") == 0.0 && p.at("step2") == 0.0 && p.at("step3") == 0.0 && p.at("step4") == 0.0; }));

	// Alt-drag draws a ramp over the steps it crosses, and every level of it reaches the engine although a gesture's
	// steps replace one another (p. 1054).
	hold(at(0.125, 0.25), {"alt"});
	moveTo(at(0.875, 1.0), {"alt"});
	letGo(at(0.875, 1.0), {"alt"});
	REQUIRE(settles([&](const Json& p)
		{ return is(p, "step1", 0.25) && is(p, "step2", 0.5) && is(p, "step3", 0.75) && is(p, "step4", 1.0); }));

	// Shift-drag moves all of them by as much, from where the press found them: the steps that reached 0 get their
	// differences back when the drag returns (p. 1054).
	hold(at(0.125, 0.5), {"shift"});
	moveTo(at(0.125, 0.0), {"shift"});
	REQUIRE(settles([&](const Json& p)
		{ return p.at("step1") == 0.0 && p.at("step2") == 0.0 && is(p, "step3", 0.25) && is(p, "step4", 0.5); }));
	moveTo(at(0.125, 0.5), {"shift"});
	letGo(at(0.125, 0.5), {"shift"});
	REQUIRE(settles([&](const Json& p)
		{ return is(p, "step1", 0.25) && is(p, "step2", 0.5) && is(p, "step3", 0.75) && p.at("step4") == 1.0; }));

	// Slope and Slope Amount ramp a step from the level of the one before it to its own over the first part of it,
	// where Slope says that its edge rises or falls, as the engine plays it (p. 1053). A quarter of the width each
	// here: step 2 ramps up from step 1's 0.0 and step 1 down from step 4's 1.0, halfway through its Slope Amount.
	const auto sloped = [&](double slope, double amount)
	{
		window.call("modulator.set",
			{{"modulator", step},
				{"parameters",
					{{"slope", slope}, {"slopeAmount", amount}, {"step1", 0.0}, {"step2", 0.5}, {"step3", 0.5},
						{"step4", 1.0}}}});
		window.step();
	};
	const auto drawn = [&](double across) { return window.graphLevelAt(across); };
	sloped(3, 0.5); // all edges, over the first half of a step
	REQUIRE(window.wait([&] { return std::abs(drawn(0.3125) - 0.25) < 1e-6; }));
	CHECK(std::abs(drawn(0.0625) - 0.5) < 1e-6); // step 1's falling edge, halfway down from 1.0
	CHECK(std::abs(drawn(0.375) - 0.5) < 1e-6);  // step 2's own level, and flat after
	CHECK(std::abs(drawn(0.5625) - 0.5) < 1e-6); // a level edge keeps the level it has
	sloped(3, 1.0);                              // all edges, over the whole step
	REQUIRE(window.wait([&] { return std::abs(drawn(0.375) - 0.25) < 1e-6; }));
	CHECK(std::abs(drawn(0.4375) - 0.375) < 1e-6);
	sloped(0, 0.5); // no edge ramps
	REQUIRE(window.wait([&] { return std::abs(drawn(0.3125) - 0.5) < 1e-6; }));
	CHECK(std::abs(drawn(0.0625)) < 1e-6);
	sloped(1, 0.5); // the rising edges only
	REQUIRE(window.wait([&] { return std::abs(drawn(0.3125) - 0.25) < 1e-6; }));
	CHECK(std::abs(drawn(0.0625)) < 1e-6);
	sloped(2, 0.5); // the falling edges only
	REQUIRE(window.wait([&] { return std::abs(drawn(0.0625) - 0.5) < 1e-6; }));
	CHECK(std::abs(drawn(0.3125) - 0.5) < 1e-6);
	sloped(3, 0.0); // a Slope Amount of 0 jumps to the level at once, so every step is flat at its own
	REQUIRE(window.wait([&] { return std::abs(drawn(0.0625)) < 1e-6; }));
	CHECK(std::abs(drawn(0.3125) - 0.5) < 1e-6);

	// A Shaper shows a node at each end of its envelope and one in between (p. 1056).
	window.call("modulator.remove", {{"modulator", step}});
	window.call("modulator.add",
		{{"track", track}, {"type", "shaper"},
			{"nodes",
				Json::array({{{"position", 0.0}, {"value", 0.0}}, {{"position", 0.5}, {"value", 1.0}},
					{{"position", 1.0}, {"value", 0.0}}})}});
	REQUIRE(window.wait([&] { return window.elements(graph + " .modulator-node").size() == 3; }));
	const auto nodes = [&] { return window.modulators(track).at(0).at("nodes"); };

	// A double click on the curve adds a node there, and one on the node deletes it (p. 1056). The display follows the
	// engine a little later, and a press acts on what it shows: each one waits for the display.
	const auto shown = [&] { return window.elements(graph + " .modulator-node").size(); };
	press(at(0.75, 0.2), 2);
	REQUIRE(window.wait([&] { return nodes().size() == 4 && shown() == 4; }));
	press(at(0.75, 0.2), 2);
	REQUIRE(window.wait([&] { return nodes().size() == 3 && shown() == 3; }));

	// A drag on the curve bends the segment there, and a falling one bends the way the mouse goes: upwards (p. 1056).
	hold(at(0.75, 0.5));
	moveTo(at(0.75, 0.75));
	letGo(at(0.75, 0.75));
	REQUIRE(window.wait([&] { return nodes().at(1).at("curve").get<double>() < -0.1; }));

	// Ctrl-click makes a segment straight again, on the curve, where a bent segment is (p. 1056).
	const Json shaper = window.modulators(track).at(0).at("id");
	window.call("modulator.set",
		{{"modulator", shaper},
			{"nodes",
				Json::array({{{"position", 0.0}, {"value", 0.0}, {"curve", 0.0}},
					{{"position", 0.5}, {"value", 1.0}, {"curve", 0.5}},
					{{"position", 1.0}, {"value", 0.0}, {"curve", 0.0}}})}});
	REQUIRE(window.wait([&] { return nodes().at(1).at("curve") == 0.5; }));
	REQUIRE(window.wait([&] { return drawn(0.75) < 0.3; })); // bent down: the drag above had bent it up
	// The press lets the segment go once it is straight, and moves again by one pixel before it lets go: RmlUi starts
	// a drag with the mouse's first movement, however small, which would bend the segment from the curve the press
	// found (p. 1056).
	const ui::Point onSegment = at(0.75, 0.18);
	hold(onSegment, {"ctrl"});
	moveTo({onSegment.x + 1, onSegment.y}, {"ctrl"});
	letGo({onSegment.x + 1, onSegment.y}, {"ctrl"});
	REQUIRE(window.wait([&] { return nodes().at(1).at("curve") == 0.0; }));

	// Ctrl-drag on a node keeps it to the time axis (p. 1056).
	hold(at(0.5, 1.0), {"ctrl"});
	moveTo(at(0.75, 0.5), {"ctrl"});
	letGo(at(0.75, 0.5), {"ctrl"});
	REQUIRE(window.wait(
		[&] { return nodes().at(1).at("value") == 1.0 && nodes().at(1).at("position").get<double>() > 0.6; }));

	// A node dragged onto its neighbour keeps a gap to it, which the engine needs to tell them apart.
	window.call("modulator.set",
		{{"modulator", shaper},
			{"nodes",
				Json::array({{{"position", 0.0}, {"value", 0.0}}, {{"position", 0.4}, {"value", 1.0}},
					{{"position", 0.6}, {"value", 0.5}}, {{"position", 1.0}, {"value", 0.0}}})}});
	REQUIRE(window.wait([&] { return window.elements(graph + " .modulator-node").size() == 4; }));
	hold(at(0.4, 1.0));
	moveTo(at(0.95, 1.0));
	letGo(at(0.95, 1.0));
	REQUIRE(window.wait([&] { return nodes().at(1).at("position").get<double>() > 0.5; }));
	CHECK(nodes().at(1).at("position").get<double>() < 0.6);

	// Neighbours that are closer than that gap leave a node where it is, and nothing goes to the engine.
	window.call("modulator.set",
		{{"modulator", shaper},
			{"nodes",
				Json::array({{{"position", 0.0}, {"value", 0.0}}, {{"position", 0.4}, {"value", 0.25}},
					{{"position", 0.401}, {"value", 0.5}}, {{"position", 0.404}, {"value", 0.75}},
					{{"position", 1.0}, {"value", 0.0}}})}});
	REQUIRE(window.wait([&] { return window.elements(graph + " .modulator-node").size() == 5; }));
	const auto middle = [&] { return nodes().at(2).at("position").get<double>(); };
	REQUIRE(window.wait([&] { return std::abs(middle() - 0.401) < 1e-9; }));
	hold(at(0.401, 0.5));
	moveTo(at(0.95, 0.5));
	letGo(at(0.95, 0.5));
	window.step();
	CHECK(std::abs(middle() - 0.401) < 1e-9);
}

TEST_CASE("a Step Modulator's tools and a Shaper's grid and curve types change what its editor shows", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	window.select(track);
	window.openModulators();
	REQUIRE(window.wait([&] { return window.has("#modulators-slots .modulator-tile[data-type=step]"); }));
	window.click("#modulators-slots .modulator-tile[data-type=step]");
	REQUIRE(window.wait([&] { return window.modulators(track).size() == 1; }));
	const uint64_t step = window.modulators(track).at(0).at("id").get<uint64_t>();
	window.call("modulator.set",
		{{"modulator", step},
			{"parameters", {{"numberOfSteps", 4}, {"step1", 0.1}, {"step2", 0.3}, {"step3", 0.6}, {"step4", 1.0}}}});
	const std::string graph = "#modulators-slots .modulator-graph";
	const std::string tools = "#modulators-slots .modulator-graph-tools ";
	REQUIRE(window.wait(
		[&]
		{
			return window.has(graph) && window.elements(graph + " .modulator-node").size() == 4 &&
				window.modulators(track).at(0).at("parameters").at("step3") == 0.6;
		}));
	const auto settings = [&] { return window.modulators(track).at(0).at("parameters"); };
	const auto position = [&] { return window.call("history.get").at("position").get<int>(); };
	// The graphical editor's tools are under the graph (pp. 1053-1054).
	REQUIRE(window.wait([&] { return window.has(tools + "button[action=reverseSteps]"); }));
	CHECK(window.has(tools + "button[action=shiftLeft]"));
	CHECK(window.has(tools + "button[action=shiftRight]"));
	CHECK(window.has(tools + "button[action=graphSnap]"));
	// A Step Modulator has no grid lines: Grid Resolution is a Shaper's (p. 1055).
	CHECK(window.elements(graph + " .modulator-grid-line").empty());

	// Reverse turns the order of the steps around, one undo step.
	const int reversed = position();
	window.click(tools + "button[action=reverseSteps]");
	REQUIRE(window.wait(
		[&]
		{
			const Json p = settings();
			return p.at("step1") == 1.0 && p.at("step2") == 0.6 && p.at("step3") == 0.3 && p.at("step4") == 0.1;
		}));
	REQUIRE(window.wait([&] { return position() == reversed + 1; }));

	// Shift Left moves the pattern one step to the left and the first step around to the last, and Shift Right back.
	window.click(tools + "button[action=shiftLeft]");
	REQUIRE(window.wait(
		[&]
		{
			const Json p = settings();
			return p.at("step1") == 0.6 && p.at("step2") == 0.3 && p.at("step3") == 0.1 && p.at("step4") == 1.0;
		}));
	window.click(tools + "button[action=shiftRight]");
	REQUIRE(window.wait(
		[&]
		{
			const Json p = settings();
			return p.at("step1") == 1.0 && p.at("step2") == 0.6 && p.at("step3") == 0.3 && p.at("step4") == 0.1;
		}));

	// A press sets a step's level, and with Snap to Grid it comes in twelfths of the range (p. 1053).
	const auto at = [&](double across, double up)
	{
		const Json box = window.elements(graph).at(0).at("box");
		const double width = box.at("width").get<double>();
		const double height = box.at("height").get<double>();
		REQUIRE(height >= 24.0);
		return ui::Point{static_cast<int>(std::lround(box.at("x").get<double>() + (across * width))),
			static_cast<int>(std::lround(box.at("y").get<double>() + ((1.0 - up) * height)))};
	};
	const auto press = [&](ui::Point point, int count, const std::vector<std::string>& modifiers = {})
	{
		window.app.ui().click(std::nullopt, {"", 0, point}, ui::MouseButton::Left, count, modifiers);
		window.step();
	};
	const auto level = [&] { return settings().at("step1").get<double>(); };
	const std::string snap = tools + "button[action=graphSnap]";
	window.click(snap);
	REQUIRE(window.wait([&] { return window.hasClass(snap, "checked"); }));
	press(at(0.125, 0.55), 1);
	// The range as well as the twelfths: the level before the press is 1.0, which is a twelfth too, so the twelfths
	// alone would let the old value pass.
	REQUIRE(window.wait(
		[&]
		{
			const double value = level() * 12.0;
			return std::abs(value - std::round(value)) < 1e-9 && level() > 0.45 && level() < 0.65;
		}));

	// Without Snap to Grid the level is the one the mouse is at, and a drag moves it by as much.
	window.click(snap);
	REQUIRE(window.wait([&] { return !window.hasClass(snap, "checked"); }));
	press(at(0.125, 0.55), 1);
	REQUIRE(window.wait(
		[&]
		{
			const double value = level() * 12.0;
			return std::abs(value - std::round(value)) > 0.2;
		}));
	// A symmetric ramp, which Shift-Alt-drag draws, comes back at the other end of the sequence (p. 1054).
	window.app.ui().press(std::nullopt, {"", 0, at(0.125, 0.25)}, ui::MouseButton::Left, {"alt", "shift"});
	window.step();
	window.app.ui().move(std::nullopt, {"", 0, at(0.375, 0.75)}, {"alt", "shift"});
	window.step();
	window.app.ui().release(std::nullopt, {"", 0, at(0.375, 0.75)}, ui::MouseButton::Left, {"alt", "shift"});
	window.step();
	REQUIRE(window.wait(
		[&]
		{
			const Json p = settings();
			return std::abs(p.at("step1").get<double>() - 0.25) < 0.05 &&
				std::abs(p.at("step2").get<double>() - 0.75) < 0.05 &&
				std::abs(p.at("step3").get<double>() - 0.75) < 0.05 &&
				std::abs(p.at("step4").get<double>() - 0.25) < 0.05;
		}));

	// A Shaper's Grid Resolution draws that many lines over its envelope, and Snap to Grid puts a node that a double
	// click adds on one of them (p. 1055).
	window.call("modulator.remove", {{"modulator", step}});
	window.call("modulator.add",
		{{"track", track}, {"type", "shaper"},
			{"nodes", Json::array({{{"position", 0.0}, {"value", 0.0}}, {{"position", 1.0}, {"value", 0.0}}})}});
	REQUIRE(window.wait(
		[&]
		{
			return window.elements(graph + " .modulator-node").size() == 2 &&
				window.has(tools + "button[data-curve=adsr]");
		}));
	// A new Shaper's Grid Resolution starts at 3, so that Snap to Grid puts a node on a line at once.
	REQUIRE(window.wait([&] { return window.elements(graph + " .modulator-grid-line").size() == 3; }));
	const std::string resolution = tools + "valuefield[action=gridResolution]";
	REQUIRE(window.wait([&] { return window.has(resolution); }));
	window.app.ui().click(std::nullopt, {resolution, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	window.key("Mod+A");
	window.type("4");
	window.key("Enter");
	REQUIRE(window.wait([&] { return window.elements(graph + " .modulator-grid-line").size() == 4; }));
	const auto nodes = [&] { return window.modulators(track).at(0).at("nodes"); };
	// Snap to Grid puts the node that a double click adds on one of those lines.
	window.click(snap);
	REQUIRE(window.wait([&] { return window.hasClass(snap, "checked"); }));
	press(at(0.62, 0.5), 2);
	REQUIRE(window.wait([&] { return nodes().size() == 3; }));
	CHECK(std::abs(nodes().at(1).at("position").get<double>() - 0.6) < 1e-9);

	// A curve type puts a shape of the manual's into the envelope, which its nodes then shape further.
	window.click(tools + "button[data-curve=adsr]");
	REQUIRE(window.wait([&] { return nodes().size() == 5; }));
	CHECK(std::abs(nodes().at(1).at("position").get<double>() - 0.1) < 1e-9);
	CHECK(nodes().at(1).at("value") == 1.0);
	CHECK(nodes().at(4).at("value") == 0.0);
	window.click(tools + "button[data-curve=flat]");
	REQUIRE(window.wait([&] { return nodes().size() == 2; }));
	CHECK(nodes().at(0).at("value") == 0.5);
	CHECK(nodes().at(1).at("value") == 0.5);
}

TEST_CASE("a slot shows a graphical editor's tools only for a Step Modulator and a Shaper", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	window.select(track);
	window.openModulators();
	// An LFO, a Random, an Envelope Follower and a Sample & Hold have nothing for the tools to change (pp. 1053,
	// 1055): their slots show their graph alone.
	for (const char* type : {"lfo", "random", "envelopeFollower", "sampleHold"})
		window.call("modulator.add", {{"track", track}, {"type", type}});
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .modulator-graph").size() == 4; }));
	CHECK(window.elements("#modulators-slots .modulator-graph-tools").empty());

	// The two editors' slots show them, Snap to Grid for both.
	for (const char* type : {"step", "shaper"})
		window.call("modulator.add", {{"track", track}, {"type", type}});
	REQUIRE(window.wait([&] { return window.elements("#modulators-slots .modulator-graph-tools").size() == 2; }));
	CHECK(window.elements("#modulators-slots .modulator-graph-tools button[action=graphSnap]").size() == 2);
}

TEST_CASE("Snap to Grid and Grid Resolution show on every graphical editor of the panel", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	window.select(track);
	window.openModulators();
	for (const char* type : {"step", "shaper", "shaper"})
		window.call("modulator.add", {{"track", track}, {"type", type}});
	REQUIRE(window.wait([&] { return window.modulators(track).size() == 3; }));
	const auto slot = [](size_t index)
	{ return "#modulators-slots .modulator[data-slot=" + std::to_string(index) + "] "; };
	const std::string stepSnap = slot(0) + "button[action=graphSnap]";
	const std::string firstSnap = slot(1) + "button[action=graphSnap]";
	const std::string secondSnap = slot(2) + "button[action=graphSnap]";
	REQUIRE(window.wait([&] { return window.has(stepSnap) && window.has(firstSnap) && window.has(secondSnap); }));
	// A click on the Step Modulator's button shows on the Shapers' too (pp. 1053, 1055).
	window.click(stepSnap);
	REQUIRE(window.wait([&] { return window.hasClass(stepSnap, "checked"); }));
	CHECK(window.hasClass(firstSnap, "checked"));
	CHECK(window.hasClass(secondSnap, "checked"));
	// A click on a button that shows snapping on turns it off for all of them, rather than switching it on again.
	window.click(secondSnap);
	REQUIRE(window.wait([&] { return !window.hasClass(secondSnap, "checked"); }));
	CHECK(!window.hasClass(stepSnap, "checked"));
	CHECK(!window.hasClass(firstSnap, "checked"));

	// Grid Resolution is the panel's as well: a number typed into one Shaper's field shows in the other's, and in
	// both graphs.
	const std::string firstResolution = slot(1) + "valuefield[action=gridResolution]";
	const std::string secondResolution = slot(2) + "valuefield[action=gridResolution]";
	REQUIRE(window.wait([&] { return window.has(firstResolution) && window.has(secondResolution); }));
	CHECK(window.text(secondResolution + " .valuefield-text") == "3");
	window.app.ui().click(std::nullopt, {firstResolution, 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	window.key("Mod+A");
	window.type("5");
	window.key("Enter");
	REQUIRE(window.wait([&] { return window.text(secondResolution + " .valuefield-text") == "5"; }));
	CHECK(window.elements(slot(2) + ".modulator-grid-line").size() == 5);
}

TEST_CASE("two clicks on Shift Left move a Step Modulator's pattern two steps", "[ui]")
{
	Window window;
	const uint64_t track = window.addTrack("audio");
	window.select(track);
	window.openModulators();
	window.call("modulator.add", {{"track", track}, {"type", "step"}});
	REQUIRE(window.wait([&] { return window.modulators(track).size() == 1; }));
	const uint64_t step = window.modulators(track).at(0).at("id").get<uint64_t>();
	window.call("modulator.set",
		{{"modulator", step},
			{"parameters", {{"numberOfSteps", 4}, {"step1", 0.1}, {"step2", 0.3}, {"step3", 0.6}, {"step4", 1.0}}}});
	const std::string shiftLeft = "#modulators-slots .modulator-graph-tools button[action=shiftLeft]";
	REQUIRE(window.wait([&] { return window.has(shiftLeft); }));
	const auto settings = [&] { return window.modulators(track).at(0).at("parameters"); };
	REQUIRE(window.wait([&] { return settings().at("step4") == 1.0; }));
	// The engine has answered the panel's own modulator.list by now, and one step of the shell hands that answer on:
	// without it the first click could shift the levels that the panel held before, one step instead of two.
	window.step();
	// The second click comes before the modulator.list of the first one: it calculates from the levels that the
	// first one put into the panel's own copy, or the pattern would move one step instead of two (p. 1053).
	window.app.ui().click(std::nullopt, {shiftLeft, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	window.app.ui().click(std::nullopt, {shiftLeft, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	window.step();
	REQUIRE(window.wait(
		[&]
		{
			const Json p = settings();
			return p.at("step1") == 0.6 && p.at("step2") == 1.0 && p.at("step3") == 0.1 && p.at("step4") == 0.3;
		}));
}
