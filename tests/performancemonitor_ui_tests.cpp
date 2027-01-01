// SPDX-License-Identifier: GPL-3.0-or-later
// The audio performance monitor (#3335, docs/features/performance.md, reference manual pp. 1589-1592), driven through
// the app's automation API: Studio > Audio Performance Monitor (window.performanceMonitor) opens it. It draws the
// processing load over time with the dropouts, and shows the measurement, the audio device and the load of each plugin.
#include "engine/plugins/pluginmanager.h"
#include "plugin/plugin.h"
#include "testutils/heldjob.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/canvas.h"
#include "ui/livereload.h"
#include "uiapp.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using engine::Json;

namespace
{
	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(app.appUi().performanceMonitorWindow(), selector, 0).at("elements");
	}

	Json element(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		INFO(selector);
		REQUIRE(found.size() == 1);
		return found[0];
	}

	std::string text(test::UiApp& app, const std::string& id)
	{
		return element(app, "#performance-" + id).value("text", std::string());
	}

	bool overloaded(test::UiApp& app, const std::string& id)
	{
		return elements(app, "#performance-" + id + ".overload").size() == 1;
	}

	template <typename T> T& graph(test::UiApp& app, const char* id)
	{
		ui::Window* window = app.shell().find(app.appUi().performanceMonitorWindow());
		REQUIRE(window != nullptr);
		Rml::Element* found = window->context().GetDocument(0)->GetElementById(std::string("performance-graph-") + id);
		auto* drawn = dynamic_cast<T*>(found);
		REQUIRE(drawn != nullptr);
		return *drawn;
	}

	void toggle(test::UiApp& app)
	{
		app.keys().run("window.performanceMonitor", Json::object(), app.main(), nullptr);
	}

	void open(test::UiApp& app)
	{
		toggle(app);
		REQUIRE(app.waitUntil([&] { return app.appUi().performanceMonitor() != nullptr; }));
	}

	// Takes the milliseconds in its id for each block, e.g. "test:busy2".
	class BusyPlugin final : public plugin::Plugin
	{
	public:
		explicit BusyPlugin(std::string id) : m_time(std::stoi(id.substr(id.size() - 1)))
		{
			m_descriptor.id = std::move(id);
		}

		const plugin::Descriptor& descriptor() const override { return m_descriptor; }
		bool init() override { return true; }
		bool activate(double /*sampleRate*/, uint32_t /*minFrames*/, uint32_t /*maxFrames*/) override { return true; }
		void deactivate() override {}
		bool startProcessing() noexcept override { return true; }
		void stopProcessing() noexcept override {}
		void reset() noexcept override {}
		plugin::ProcessStatus process(const plugin::Process& /*process*/) noexcept override
		{
			const auto end = std::chrono::steady_clock::now() + m_time;
			while (std::chrono::steady_clock::now() < end)
			{
			}
			return plugin::ProcessStatus::Continue;
		}
		void* extension(std::string_view /*id*/) override { return nullptr; }

	private:
		plugin::Descriptor m_descriptor;
		std::chrono::milliseconds m_time;
	};

	uint64_t insertBusy(test::UiApp& app, const std::string& track, int milliseconds)
	{
		plugin::Descriptor descriptor;
		descriptor.id = "test:busy" + std::to_string(milliseconds);
		descriptor.format = "test";
		descriptor.name = "Busy " + std::to_string(milliseconds);
		descriptor.vendor = "GNUbase";
		descriptor.features = {"audio-effect"};
		app.engine().pluginManager().noteLoaded({descriptor.id, "", descriptor.vendor}, descriptor);
		const Json channel = app.call("track.add", {{"type", "audio"}, {"name", track}}).at("channel").at("id");
		return app.call("plugin.insert", {{"channel", channel}, {"plugin", descriptor.id}})
			.at("slot")
			.at("id")
			.get<uint64_t>();
	}
}

TEST_CASE("Studio > Audio Performance Monitor shows the load over time, the dropouts and the device", "[ui]")
{
	test::UiApp app({1000, 640});
	app.appUi().showProject();
	app.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 480}, {"captureSeconds", 1}});
	CHECK(app.ui()
			  .dom(std::nullopt, "#studio-menu menuitem[command='window.performanceMonitor']", 0)
			  .at("elements")
			  .size() == 1);
	open(app);
	auto& load = graph<ui::Curve>(app, "load");
	auto& peak = graph<ui::Curve>(app, "peak");
	auto& dropouts = graph<ui::EventLanes>(app, "dropouts");
	CHECK(load.points().empty()); // nothing measured yet, so there is no line
	CHECK(load.virginTerritory());

	// The device: ten milliseconds are 480 samples.
	REQUIRE(app.waitUntil([&] { return text(app, "block-size") == "480 samples"; }));
	const Json device = app.call("audio.get").at("device");
	CHECK(text(app, "sample-rate") == "48000\u00a0Hz");
	CHECK(text(app, "deadline") == "10.00\u00a0ms");
	CHECK(text(app, "input-latency").find(device.at("inputLatency").dump() + " samples (") == 0);
	CHECK(text(app, "output-latency").find(device.at("outputLatency").dump() + " samples (") == 0);
	CHECK(text(app, "timing-source") == device.at("name").get<std::string>());

	// A second of audio: 20 stretches of the graph, whose newest is at its right edge.
	app.call("audio.render", {{"frames", 48000}});
	REQUIRE(app.waitUntil([&] { return load.points().size() == 20; }));
	CHECK(peak.points().size() == 20);
	CHECK(load.points().back().position == Approx(1.0));
	CHECK(load.GetAttribute("end", 0.0) == Approx(1.0));
	CHECK(load.GetAttribute("start", 0.0) == Approx(1.0 - ui::PerformanceMonitor::g_graphSeconds));
	const double scale = app.appUi().performanceMonitor()->scale();
	const Json slices = app.call("audio.performanceHistory").at("slices");
	for (size_t i = 0; i < 20; ++i)
	{
		CHECK(load.points()[i].value == Approx(slices[i].at("load").get<double>() / scale));
		CHECK(peak.points()[i].value == Approx(slices[i].at("peak").get<double>() / scale));
	}
	REQUIRE(app.waitUntil([&] { return !text(app, "peak").empty(); }));
	CHECK(text(app, "load").back() == '%');
	CHECK(text(app, "average").back() == '%');
	CHECK(text(app, "disk").back() == '%');
	CHECK(text(app, "jitter").find("\u00a0ms") != std::string::npos);
	CHECK(text(app, "max-jitter").find("\u00a0ms") != std::string::npos);

	// A dropout lights the indicator and is a line in the graph; a click on the indicator starts over.
	const size_t before = dropouts.lanes().at(0).events.size(); // a busy machine may have added its own
	app.call("audio.simulateOverload");
	app.call("audio.render", {{"frames", 2400}});
	REQUIRE(app.waitUntil([&] { return load.points().size() == 21; }));
	REQUIRE(dropouts.lanes().at(0).events.size() == before + 1);
	CHECK(dropouts.lanes().at(0).events.back().end() == Approx(1.05));
	REQUIRE(
		app.waitUntil([&] { return text(app, "overloads") == app.call("audio.performance").at("overloads").dump(); }));
	CHECK(overloaded(app, "overloads"));
	app.ui().click(app.appUi().performanceMonitorWindow(), {"#performance-overloads", 0, std::nullopt},
		ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return !overloaded(app, "overloads"); }));
	CHECK(app.call("audio.performance").at("overloads") == 0);
	CHECK(text(app, "overloads") == "0");
	CHECK(load.points().size() == 21); // the graph goes on

	// Another device's settings show without opening the window again.
	app.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 960}, {"captureSeconds", 1}});
	REQUIRE(app.waitUntil([&] { return text(app, "block-size") == "960 samples"; }));
	CHECK(text(app, "deadline") == "20.00\u00a0ms");

	toggle(app);
	CHECK(app.waitUntil([&] { return app.appUi().performanceMonitor() == nullptr; }));
}

TEST_CASE("the audio performance monitor scrolls and keeps what its graph shows", "[ui]")
{
	test::UiApp app({1000, 640});
	app.appUi().showProject();
	app.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 4800}, {"captureSeconds", 1}});
	open(app);
	const auto& load = graph<ui::Curve>(app, "load");
	app.call("audio.render", {{"frames", 48000 * 40}}); // 400 blocks of a tenth of a second
	REQUIRE(app.waitUntil([&] { return !load.points().empty() && load.points().back().position > 39.95; }));
	CHECK(load.GetAttribute("start", 0.0) == Approx(10.0).margin(0.01));
	CHECK(load.points().front().position == Approx(10.0).margin(0.11));
	CHECK(load.points().size() <= 302);
}

TEST_CASE("the audio performance monitor lists the plugins by their load", "[ui]")
{
	test::UiApp app({1000, 640});
	app.appUi().showProject();
	app.engine().setRenderPluginFactory(
		[](const std::string& plugin, uint32_t /*channels*/, plugin::Host& /*host*/) -> std::unique_ptr<plugin::Plugin>
		{ return std::make_unique<BusyPlugin>(plugin); });
	app.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 4800}, {"captureSeconds", 1}});
	open(app);
	const auto rows = [&app] { return elements(app, "#performance-plugins .performance-plugin"); };
	const auto column = [&app](size_t row, const std::string& name)
	{ return elements(app, "#performance-plugins ." + name).at(row).value("text", std::string()); };
	CHECK(rows().empty());
	CHECK(element(app, "#performance-no-plugins").at("visible") == true);

	engine::Client client(app.engine());
	test::waitForPlugin(client, insertBusy(app, "<Drums>", 1));
	test::waitForPlugin(client, insertBusy(app, "Strings", 9));
	app.call("audio.render", {{"frames", 48000}});
	REQUIRE(app.waitUntil([&] { return rows().size() == 2 && column(0, "name") == "Busy 9"; }));
	CHECK(column(0, "track") == "Strings");
	CHECK(column(1, "name") == "Busy 1");
	CHECK(column(1, "track") == "<Drums>");     // user text, not markup
	CHECK(std::stod(column(0, "peak")) >= 9.0); // nine milliseconds of a hundred
	CHECK(std::stod(column(0, "load")) > std::stod(column(1, "load")));
	CHECK(element(app, "#performance-no-plugins").at("visible") == false);
}

TEST_CASE("the audio performance monitor shows the load of what is processed ahead and its dropouts", "[ui]")
{
	test::UiApp app({1000, 640});
	app.appUi().showProject();
	app.engine().setRenderPluginFactory(
		[](const std::string& plugin, uint32_t /*channels*/, plugin::Host& /*host*/) -> std::unique_ptr<plugin::Plugin>
		{ return std::make_unique<BusyPlugin>(plugin); });
	// The plugin takes a millisecond for a block of two thirds of one, so the thread that processes it ahead is late.
	app.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 32}, {"captureSeconds", 1}});
	app.call("settings.set", {{"key", "audio.prefetch"}, {"value", "off"}});
	open(app);
	REQUIRE(app.waitUntil([&] { return text(app, "ahead") == "\u2013"; })); // nothing to measure
	CHECK(!overloaded(app, "ahead"));

	engine::Client client(app.engine());
	test::waitForPlugin(client, insertBusy(app, "Strings", 1));
	app.call("settings.set", {{"key", "audio.prefetch"}, {"value", "low"}});
	REQUIRE(app.waitUntil([&] { return app.call("audio.get").at("prefetch").at("channels") == 1; }));
	app.call("transport.play");
	app.call("audio.start");
	REQUIRE(app.waitUntil([&] { return overloaded(app, "ahead"); }));
	CHECK(text(app, "ahead").back() == '%');
	// The numbers have a dropout at once, the history once its slice is full.
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json history = app.call("audio.performanceHistory");
			return std::any_of(history.at("slices").begin(), history.at("slices").end(),
				[](const Json& slice) { return slice.at("prefetchDropouts") > 0; });
		}));
	app.call("audio.stop");

	// The graph has the load and a line for each stretch with a dropout.
	const Json slices = app.call("audio.performanceHistory").at("slices");
	const auto& ahead = graph<ui::Curve>(app, "ahead");
	REQUIRE(app.waitUntil([&] { return ahead.points().size() == slices.size(); }));
	const double scale = app.appUi().performanceMonitor()->scale();
	size_t late = 0;
	for (size_t i = 0; i < slices.size(); ++i)
	{
		CHECK(ahead.points()[i].value == Approx(slices[i].at("prefetchLoad").get<double>() / scale));
		late += slices[i].at("prefetchDropouts") > 0 || slices[i].at("overloads") > 0 ? 1 : 0;
	}
	CHECK(late > 0);
	CHECK(graph<ui::EventLanes>(app, "dropouts").lanes().at(0).events.size() == late);

	app.ui().click(
		app.appUi().performanceMonitorWindow(), {"#performance-ahead", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	CHECK(app.waitUntil([&] { return !overloaded(app, "ahead"); }));
}

TEST_CASE("the audio performance monitor shows the disk's dropouts since the last reset", "[ui]")
{
	const test::TempDir dir;
	const std::string path = (dir.path() / "short.wav").u8string();
	test::Audio audio;
	audio.channels = 1;
	audio.samples.assign(48000, 0.1f);
	test::writeWav(path, audio);

	test::UiApp app({1000, 640});
	app.appUi().showProject();
	// More events in a block than a track has streams for: those without one count as dropouts.
	const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json media = app.call("media.add", {{"path", path}}).at("media").at("id");
	const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	for (int i = 0; i < 32; ++i)
		app.call("audioEvent.add",
			{{"track", track}, {"clip", clip}, {"position", i * 256}, {"length", 256}, {"offset", i * 1024}});
	app.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 8192}, {"captureSeconds", 1}});
	open(app);
	app.call("transport.play");
	app.call("audio.render", {{"frames", 8192}});
	REQUIRE(app.waitUntil([&] { return overloaded(app, "disk"); }));
	app.call("audio.resetPerformance");
	REQUIRE(app.waitUntil([&] { return !overloaded(app, "disk"); }));

	// It stays out when the window opens again.
	toggle(app);
	REQUIRE(app.waitUntil([&] { return app.appUi().performanceMonitor() == nullptr; }));
	open(app);
	REQUIRE(app.waitUntil([&] { return !text(app, "disk").empty(); }));
	CHECK(!overloaded(app, "disk"));
}

TEST_CASE("the audio performance monitor's window can close while the engine answers", "[ui]")
{
	test::UiApp app({1000, 640});
	app.appUi().showProject();
	app.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 480}, {"captureSeconds", 1}});
	open(app);
	app.call("audio.render", {{"frames", 4800}});
	REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting("audio.performanceHistory") > 0; }));
	app.shell().requestClose(app.appUi().performanceMonitorWindow());
	REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting("audio.performanceHistory") == 0; }));
	CHECK(app.appUi().performanceMonitor() == nullptr);
	open(app);
	CHECK(app.waitUntil([&] { return graph<ui::Curve>(app, "load").points().size() == 2; }));
}

TEST_CASE("live reload keeps the audio performance monitor running", "[ui]")
{
	const test::TempDir resources;
	std::filesystem::copy(GNUBASE_RESOURCES_DIR, resources.path(), std::filesystem::copy_options::recursive);
	test::UiApp app({1000, 640}, resources.path());
	app.appUi().showProject();
	app.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 480}, {"captureSeconds", 1}});
	open(app);
	app.call("audio.render", {{"frames", 4800}});
	REQUIRE(app.waitUntil([&] { return graph<ui::Curve>(app, "load").points().size() == 2; }));

	const std::filesystem::path file = resources.path() / "ui" / "performance-monitor.rml";
	std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) + std::chrono::seconds(3));
	REQUIRE(ui::reloadChangedDocuments(app.appUi().rmlui().files(), app.shell()) >= 1);
	app.call("audio.render", {{"frames", 4800}});
	CHECK(app.waitUntil([&] { return graph<ui::Curve>(app, "load").points().size() == 4; }));
	CHECK(app.waitUntil([&] { return text(app, "block-size") == "480 samples"; }));
}

TEST_CASE("the audio performance monitor has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1000, 640}, true);
	app.appUi().showProject();
	app.call("audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 480}, {"captureSeconds", 1}});
	open(app);
	app.call("audio.render", {{"frames", 4800}});
	REQUIRE(app.waitUntil([&] { return !text(app, "peak").empty() && !text(app, "block-size").empty(); }));
	const Json body = app.ui().dom(app.appUi().performanceMonitorWindow(), "body", 32).at("elements");
	REQUIRE(body.size() == 1);
	INFO(body[0].dump());
	CHECK(test::translatedTree(body[0]));
}
