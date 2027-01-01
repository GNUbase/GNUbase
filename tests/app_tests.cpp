// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/appsafemode.h"
#include "app/headless.h"
#include "app/options.h"
#include "app/resources.h"
#include "app/scripttool.h"
#include "engine/engine.h"
#include "mcp/server.h"
#include "platform/audio/dummydevice.h"
#include "platform/files.h"
#include "testutils/testutils.h"
#include "ui/stringtable.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using gnubase::engine::Json;
using namespace gnubase::app;
using Catch::Matchers::ContainsSubstring;

TEST_CASE("the UI accepts startup pseudo-localization mode", "[unit]")
{
	CHECK(!parseOptions({}).pseudoLocalized);
	CHECK(parseOptions({"--pseudo-localize"}).pseudoLocalized);
	CHECK_THAT(usage(), ContainsSubstring("--pseudo-localize"));
}

namespace
{
	std::string message(int id, const std::string& method, const Json& params = Json::object())
	{
		return Json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}}.dump() + "\n";
	}

	std::string callTool(int id, const std::string& tool, const Json& arguments = Json::object())
	{
		return message(id, "tools/call", {{"name", tool}, {"arguments", arguments}});
	}

	// The MCP session of the acceptance test: render half a second of a sine on the device input through the
	// project and fetch the first output samples.
	std::string renderSession()
	{
		return message(1, "initialize", {{"protocolVersion", "2025-06-18"}}) + callTool(2, "project_get") +
			callTool(
				3, "audio_setDevice", {{"blockSize", 128}, {"captureSeconds", 1}, {"input", {{"processor", "sine"}}}}) +
			callTool(4, "audio_render", {{"frames", 24000}}) +
			callTool(5, "audio_capture", {{"channel", 0}, {"start", 0}, {"frames", 1000}});
	}

	// Responses by request id.
	std::vector<Json> responses(const std::string& output)
	{
		std::vector<Json> result(16);
		std::istringstream lines(output);
		for (std::string line; std::getline(lines, line);)
		{
			const Json response = Json::parse(line);
			result.at(response.at("id").get<size_t>()) = response;
		}
		return result;
	}

	// A project with one audio track, which monitors the device input.
	std::string saveProject(const gnubase::test::TempDir& dir)
	{
		gnubase::engine::Engine engine;
		gnubase::engine::Client client(engine);
		const gnubase::engine::Result track = client.call("track.add", {{"type", "audio"}});
		REQUIRE(track.ok());
		REQUIRE(client.call("channel.set", {{"channel", track.value.at("channel").at("id")}, {"monitor", true}}).ok());
		const std::string path = (dir.path() / "one track.dawproject").u8string();
		REQUIRE(client.call("project.save", {{"path", path}}).ok());
		return path;
	}

	void checkRendered(const std::vector<Json>& results)
	{
		CHECK(results[2].at("result").at("structuredContent").at("tracks").size() == 1);
		CHECK(results[4].at("result").at("isError") == false);
		const Json samples = results[5].at("result").at("structuredContent").at("samples");
		REQUIRE(samples.size() == 1000);
		const auto loudest = std::max_element(samples.begin(), samples.end(),
			[](const Json& a, const Json& b) { return std::abs(a.get<double>()) < std::abs(b.get<double>()); });
		CHECK(std::abs(loudest->get<double>()) > 0.1); // the sine came through
	}
}

TEST_CASE("the command line selects headless mode, the MCP transport, the audio device and the project", "[unit]")
{
	const Options defaults = parseOptions({});
	CHECK_FALSE(defaults.headless);
	CHECK(defaults.transport == Transport::Stdio);
	CHECK(defaults.audio.empty()); // headless the dummy device, with the UI the one chosen last
	CHECK(!defaults.sampleRate.has_value());
	CHECK(!defaults.blockSize.has_value());

	const Options options = parseOptions({"--headless", "--mcp-http=8123", "--project", "song.dawproject", "--audio",
		"dummy", "--sample-rate", "44100", "--block-size", "512"});
	CHECK(options.headless);
	CHECK(options.transport == Transport::Http);
	CHECK(options.port == 8123);
	CHECK(options.project == "song.dawproject");
	CHECK(options.audio == "dummy");
	CHECK(options.sampleRate == std::optional<double>(44100.0));
	CHECK(options.blockSize == std::optional<int64_t>(512));
	CHECK(parseOptions({"--headless", "--mcp-http"}).port == 0);      // a free port
	CHECK(parseOptions({"--mcp-http"}).transport == Transport::Http); // the windowed app with the UI tools
	CHECK_THROWS_AS(parseOptions({"--mcp-stdio"}), UsageError);       // stdin and stdout are the terminal's
	CHECK_THROWS_AS(parseOptions({"--script", "check.lua"}), UsageError);
	CHECK(parseOptions({"--help"}).help);
	CHECK(parseOptions({"--version"}).version);

	// A file without an option, as a file manager gives it, is the project to open; there is only one.
	CHECK(parseOptions({"song.dawproject"}).project == "song.dawproject");
	const Options file = parseOptions({"--audio", "dummy", "My Song.dawproject", "--block-size", "512"});
	CHECK(file.project == "My Song.dawproject");
	CHECK(file.audio == "dummy");
	CHECK(file.blockSize == std::optional<int64_t>(512));
	CHECK_THROWS_WITH(parseOptions({"a.dawproject", "b.dawproject"}),
		"Kuhbeat opens one project: a.dawproject or b.dawproject, not both");
	CHECK_THROWS_AS(parseOptions({"--project", "a.dawproject", "b.dawproject"}), UsageError);
	CHECK_THROWS_AS(parseOptions({""}), UsageError);

	CHECK_THROWS_AS(parseOptions({"--nothing"}), UsageError);
	CHECK_THROWS_AS(parseOptions({"--project"}), UsageError);
	CHECK_THROWS_AS(parseOptions({"--sample-rate", "fast"}), UsageError);
	CHECK_THROWS_AS(parseOptions({"--block-size", "12x"}), UsageError);
	CHECK_THROWS_AS(parseOptions({"--mcp-http=port"}), UsageError);
	CHECK_THROWS_AS(parseOptions({"--audio", "nothing"}), UsageError); // no backend of this build
	CHECK(parseOptions({"--headless", "--script", "check.lua"}).script == "check.lua");
	CHECK_THROWS_AS(parseOptions({"--script"}), UsageError);
	CHECK_THROWS_AS(parseOptions({"--headless", "--script", "a.lua", "--mcp-http"}), UsageError); // one or the other
	CHECK_THAT(usage(), ContainsSubstring("--headless"));
}

TEST_CASE("the command line chooses the settings folder, by default the user's", "[unit]")
{
	CHECK(parseOptions({}).settings.empty());
	CHECK(parseOptions({"--settings", "portable/settings"}).settings == "portable/settings");
	CHECK_THROWS_AS(parseOptions({"--settings"}), UsageError);
	CHECK(settingsDirectory(parseOptions({"--settings", "portable"})) == std::filesystem::u8path("portable"));
	CHECK(settingsDirectory(parseOptions({})) == gnubase::files::settingsDirectory());
	CHECK_THAT(usage(), ContainsSubstring("--settings"));
}

TEST_CASE("GNUbase finds its resources next to the program, else in the source tree it was built from", "[unit]")
{
	const gnubase::test::TempDir temp;
	const std::filesystem::path program = temp.path() / "bin" / "gnubase";
	const std::filesystem::path source = temp.path() / "source" / "resources";
	CHECK_FALSE(findResources(program, source).has_value());

	std::filesystem::create_directories(source);
	CHECK(findResources(program, source) == source);

	// An installation's resources win over the source tree's.
	std::filesystem::create_directories(temp.path() / "bin" / "resources");
	CHECK(findResources(program, source) == temp.path() / "bin" / "resources");

	// The tests have none next to them, so they find the source tree's, with the fonts' manifest.
	const std::optional<std::filesystem::path> own = findResources();
	REQUIRE(own.has_value());
	CHECK(std::filesystem::is_regular_file(own.value_or(std::filesystem::path()) / "fonts" / "fonts.json"));
}

TEST_CASE("the safe start mode's questions take their text from the string table", "[unit]")
{
	// #52, docs/features/localization.md: the mode comes before the engine and the UI, so windowed.cpp reads the
	// table first; its questions and buttons are safeMode.* messages, which a translation and pseudo mode reach.
	const gnubase::ui::StringTable strings(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json");
	const gnubase::app::SafeModeTexts texts = gnubase::app::safeModeTexts(strings);
	CHECK(texts.title == strings.text("safeMode.title"));
	CHECK(texts.plugins == strings.text("safeMode.plugins"));
	CHECK(texts.preferences == strings.text("safeMode.preferences"));
	CHECK(texts.pluginButtons ==
		std::array<std::string, 2>{strings.text("safeMode.keepPlugins"), strings.text("safeMode.deactivatePlugins")});
	CHECK(texts.preferenceButtons ==
		std::array<std::string, 3>{
			strings.text("safeMode.useCurrent"), strings.text("safeMode.disable"), strings.text("safeMode.delete")});
	// The English texts it falls back to are the table's English ones, so that the two can't drift apart.
	const gnubase::app::SafeModeTexts english;
	CHECK(texts.title == english.title);
	CHECK(texts.plugins == english.plugins);
	CHECK(texts.preferences == english.preferences);
	CHECK(texts.pluginButtons == english.pluginButtons);
	CHECK(texts.preferenceButtons == english.preferenceButtons);

	// In pseudo mode they are the mode's transformed text, so that a question that got longer shows as such.
	gnubase::ui::StringTable pseudo(std::filesystem::path(GNUBASE_RESOURCES_DIR) / "strings" / "en.json");
	pseudo.setPseudoLocalized(true);
	const gnubase::app::SafeModeTexts shown = gnubase::app::safeModeTexts(pseudo);
	CHECK(shown.title == pseudo.text("safeMode.title"));
	CHECK(shown.title != texts.title);
	CHECK(shown.preferences == pseudo.text("safeMode.preferences"));
}

TEST_CASE("MCP clients run Lua scripts in a sandbox with script_run", "[unit]")
{
	gnubase::engine::Engine engine;
	gnubase::mcp::Server server(engine);
	addScriptTool(server, engine);
	const auto call = [&server](const std::string& code)
	{
		const Json request = Json::parse(callTool(1, "script_run", {{"code", code}, {"name", "agent.lua"}}));
		return server.handle(request).value_or(Json()).at("result");
	};

	const Json tools = server.handle(Json::parse(message(1, "tools/list"))).value_or(Json()).at("result").at("tools");
	CHECK(std::any_of(tools.begin(), tools.end(), [](const Json& tool) { return tool.at("name") == "script_run"; }));

	const Json printed = call("print('version', gnubase.engine.version().version)");
	CHECK(printed.at("isError") == false);
	CHECK(printed.at("structuredContent").at("output") == std::string("version\t") + GNUBASE_VERSION + "\n");

	const Json failed = call("print('before'); error('nope')");
	CHECK(failed.at("isError") == true);
	const std::string text = failed.at("content").at(0).at("text").get<std::string>();
	CHECK_THAT(text, ContainsSubstring("agent.lua:1: nope"));
	CHECK_THAT(text, ContainsSubstring("before")); // what it printed until then

	CHECK(call("io.open('secret.txt')").at("isError") == true); // no files
}

TEST_CASE("MCP clients run Lua test cases with script_run", "[unit]")
{
	gnubase::engine::Engine engine;
	gnubase::mcp::Server server(engine);
	addScriptTool(server, engine);
	const auto call = [&server](const std::string& code)
	{
		const Json request = Json::parse(callTool(1, "script_run", {{"code", code}, {"name", "agent.lua"}}));
		return server.handle(request).value_or(Json()).at("result");
	};

	const Json passed =
		call("gnubase.test.case('has a version', function() gnubase.test.ok(gnubase.engine.version().version) end)");
	CHECK(passed.at("isError") == false);
	CHECK(passed.at("structuredContent").at("output") == "1..1\nok 1 - has a version\n");

	const Json failed = call("local test = gnubase.test\ntest.case('adds', function()\n\ttest.equal(1 + 1, 3)\nend)");
	CHECK(failed.at("isError") == true);
	const std::string text = failed.at("content").at(0).at("text").get<std::string>();
	CHECK_THAT(text, ContainsSubstring("not ok 1 - adds\n# agent.lua:3: expected 3, got 2\n"));
	CHECK_THAT(text, ContainsSubstring("1 of 1 test cases failed: adds"));
}

TEST_CASE("headless GNUbase loads a project and renders it for an MCP client on stdio", "[integration]")
{
	const gnubase::test::TempDir dir;
	Options options;
	options.headless = true;
	options.project = saveProject(dir);
	std::istringstream in(renderSession());
	std::ostringstream out;
	std::ostringstream err;
	CHECK(runHeadless(options, in, out, err) == g_exitOk);
	CHECK(err.str().empty());
	checkRendered(responses(out.str()));
}

TEST_CASE("headless GNUbase reports a project it cannot load", "[integration]")
{
	Options options;
	options.headless = true;
	options.project = "no such file.dawproject";
	std::istringstream in;
	std::ostringstream out;
	std::ostringstream err;
	CHECK(runHeadless(options, in, out, err) == g_exitSetup);
	CHECK_THAT(err.str(), ContainsSubstring("no such file.dawproject"));
	CHECK(out.str().empty()); // stdout belongs to MCP
}

namespace
{
	// The acceptance script for Lua: build a project, render it and check the level.
	constexpr const char* g_renderScript = R"(
gnubase.project.new()
local track = gnubase.track.add{type = "audio"}
gnubase.channel.set{channel = track.channel.id, monitor = true} -- hears the device input
gnubase.audio.setDevice{blockSize = 128, captureSeconds = 1, input = {processor = "sine"}}
gnubase.audio.render{frames = 24000}
local peak = 0
for _, sample in ipairs(gnubase.audio.capture{channel = 0, start = 0, frames = 24000}.samples) do
	peak = math.max(peak, math.abs(sample))
end
print(string.format("peak %.2f", peak))
assert(peak > 0.4, "too quiet")
)";

	std::filesystem::path writeScript(
		const gnubase::test::TempDir& dir, const std::string& name, const std::string& code)
	{
		const std::filesystem::path file = dir.path() / name;
		std::ofstream(file) << code;
		return file;
	}
}

TEST_CASE("headless GNUbase runs a Lua script that renders a project and checks its level", "[integration]")
{
	const gnubase::test::TempDir dir;
	Options options;
	options.headless = true;
	options.script = writeScript(dir, "render.lua", g_renderScript).u8string();
	std::istringstream in;
	std::ostringstream out;
	std::ostringstream err;
	CHECK(runHeadless(options, in, out, err) == g_exitOk);
	CHECK(out.str() == "peak 0.50\n"); // the sine generator's default level
	CHECK(err.str().empty());

	options.script = writeScript(dir, "fail.lua", "local level = 0\nassert(level > 1, 'too quiet')\n").u8string();
	CHECK(runHeadless(options, in, out, err) == g_exitScript);
	CHECK_THAT(err.str(), ContainsSubstring("fail.lua:2: too quiet"));
}

TEST_CASE("headless GNUbase keeps the settings in the folder it is given", "[integration]")
{
	const gnubase::test::TempDir dir;
	Options options;
	options.headless = true;
	options.settings = (dir.path() / "settings").u8string();
	options.script = writeScript(dir, "scale.lua", "gnubase.settings.set{key = 'ui.scale', value = 2}\n").u8string();
	std::istringstream in;
	std::ostringstream out;
	std::ostringstream err;
	CHECK(runHeadless(options, in, out, err) == g_exitOk);
	CHECK(err.str().empty());
	CHECK(Json::parse(gnubase::test::readText(dir.path() / "settings" / "settings.json")).at("values") ==
		Json{{"ui.scale", 2}});
}

namespace
{
	// An audio interface without hardware, fake-1, that runs like the dummy device.
	class FakeDevice : public gnubase::audio::DummyDevice
	{
	public:
		explicit FakeDevice(const gnubase::audio::DeviceFormat& format) : DummyDevice(format, 0) {}

		gnubase::audio::DeviceInfo info() const override
		{
			gnubase::audio::DeviceInfo info = DummyDevice::info();
			info.id = "fake-1";
			info.name = "Fake interface";
			return info;
		}
	};

	struct FakeState
	{
		std::atomic<int> failOpens{0}; // the next opens that fail, as a transient driver error
	};

	class FakeBackend : public gnubase::audio::Backend
	{
	public:
		explicit FakeBackend(std::shared_ptr<FakeState> state = std::make_shared<FakeState>())
			: m_state(std::move(state))
		{
		}

		std::string name() const override { return "fake"; }
		std::string defaultDevice() override { return "fake-1"; }

		std::vector<gnubase::audio::DeviceInfo> devices() override
		{
			return {FakeDevice(gnubase::audio::DeviceFormat{}).info()};
		}

		std::unique_ptr<gnubase::audio::Device> open(const gnubase::audio::DeviceConfig& config) override
		{
			if (!config.device.empty() && config.device != "fake-1")
				throw gnubase::audio::DeviceError("no device " + config.device);
			if (m_state->failOpens > 0)
			{
				--m_state->failOpens;
				throw gnubase::audio::DeviceError("fake-1 is temporarily unavailable");
			}
			// Unlike the dummy device, the driver runs at 44100 Hz and blocks of 512 frames unless asked otherwise.
			gnubase::audio::DeviceFormat format;
			format.sampleRate = config.sampleRate == 0.0 ? 44100.0 : config.sampleRate;
			format.blockSize = config.blockSize == 0 ? 512 : config.blockSize;
			return std::make_unique<FakeDevice>(format);
		}

	private:
		std::shared_ptr<FakeState> m_state;
	};

	// The fake interface's backend, the preferred one, and the dummy device's unless told otherwise.
	std::vector<std::unique_ptr<gnubase::audio::Backend>> fakeBackends(
		bool dummy = true, std::shared_ptr<FakeState> state = std::make_shared<FakeState>())
	{
		std::vector<std::unique_ptr<gnubase::audio::Backend>> backends;
		backends.push_back(std::make_unique<FakeBackend>(std::move(state)));
		if (dummy)
			backends.push_back(std::make_unique<gnubase::audio::DummyBackend>());
		return backends;
	}

	Json call(gnubase::engine::Client& client, const std::string& command, const Json& parameters = Json::object())
	{
		const gnubase::engine::Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// Whether the transport moves past position 0 within ten seconds, as it does only on a device that runs.
	bool moves(gnubase::engine::Client& client)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (call(client, "transport.get").at("position").get<int64_t>() <= 0)
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		return true;
	}
}

TEST_CASE("the windowed app starts the device the user chose last, so Play moves the cursor at once", "[integration]")
{
	const gnubase::test::TempDir dir;
	{
		// Nothing chosen yet: the platform's default backend, which the fake one stands in for as the preferred one.
		gnubase::engine::Engine engine(fakeBackends(), dir.path());
		std::ostringstream err;
		REQUIRE(setUpWindowedEngine(engine, Options{}, err));
		CHECK(err.str().empty());
		gnubase::engine::Client client(engine);
		const Json status = call(client, "audio.get");
		CHECK(status.at("device").at("backend") == "fake");
		CHECK(status.at("running") == true);
		CHECK(status.at("failed").is_null());
		// Without --sample-rate and --block-size: the project's sample rate, which the driver supports, and the
		// driver's block size.
		CHECK(status.at("device").at("sampleRate") == 48000.0);
		CHECK(status.at("device").at("blockSize") == 512);
		call(client, "transport.play");
		CHECK(moves(client));

		// The user chooses the dummy device, as Studio Setup does.
		call(client, "audio.setDevice", {{"backend", "dummy"}, {"remember", true}});
	}
	{
		gnubase::engine::Engine engine(fakeBackends(), dir.path());
		std::ostringstream err;
		REQUIRE(setUpWindowedEngine(engine, Options{}, err));
		gnubase::engine::Client client(engine);
		const Json status = call(client, "audio.get");
		CHECK(status.at("device").at("backend") == "dummy");
		CHECK(status.at("running") == true);
		call(client, "transport.play");
		CHECK(moves(client));
		call(client, "audio.setDevice", {{"backend", "fake"}, {"device", "fake-1"}, {"remember", true}});
	}

	// The saved device again, at the sample rate and block size of the command line.
	gnubase::engine::Engine engine(fakeBackends(), dir.path());
	std::ostringstream err;
	Options options;
	options.sampleRate = 44100.0;
	options.blockSize = 128;
	REQUIRE(setUpWindowedEngine(engine, options, err));
	gnubase::engine::Client client(engine);
	const Json device = call(client, "audio.get").at("device");
	CHECK(device.at("id") == "fake-1");
	CHECK(device.at("sampleRate") == 44100.0);
	CHECK(device.at("blockSize") == 128);
}

TEST_CASE("the windowed app retries the saved audio device once, and announces the fallback when it still fails",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	const auto state = std::make_shared<FakeState>();
	{
		gnubase::engine::Engine engine(fakeBackends(true, state), dir.path());
		gnubase::engine::Client client(engine);
		call(client, "settings.set", {{"key", "audio.backend"}, {"value", "fake"}});
		call(client, "settings.set", {{"key", "audio.device"}, {"value", "fake-1"}});
	}

	// The device fails once, then opens on the second try: no fallback and nothing to announce.
	state->failOpens = 1;
	{
		gnubase::engine::Engine engine(fakeBackends(true, state), dir.path());
		gnubase::engine::Client watcher(engine);
		std::ostringstream err;
		REQUIRE(setUpWindowedEngine(engine, Options{}, err));
		CHECK(err.str().empty());
		gnubase::engine::Client client(engine);
		CHECK(call(client, "audio.get").at("device").at("id") == "fake-1");
		CHECK(state->failOpens == 0);
		while (const std::optional<gnubase::engine::Message> message = watcher.poll())
		{
			if (const auto* event = std::get_if<gnubase::engine::Event>(&*message))
				CHECK(event->name != "audio.fallback");
		}
	}

	// It fails twice: the dummy device plays, it was tried only twice, and audio.fallback says what failed and
	// which device plays instead.
	state->failOpens = 3;
	{
		gnubase::engine::Engine engine(fakeBackends(true, state), dir.path());
		gnubase::engine::Client watcher(engine);
		std::ostringstream err;
		REQUIRE(setUpWindowedEngine(engine, Options{}, err));
		CHECK(state->failOpens == 1);
		CHECK_THAT(err.str(), ContainsSubstring("cannot use the audio device (fake fake-1)"));
		CHECK_THAT(err.str(), ContainsSubstring("playing on the dummy device instead"));
		gnubase::engine::Client client(engine);
		const Json status = call(client, "audio.get");
		CHECK(status.at("device").at("backend") == "dummy");
		CHECK(status.at("failed").at("device") == "fake-1");
		const std::optional<Json> notice = gnubase::test::waitForEvent(watcher, "audio.fallback");
		REQUIRE(notice.has_value());
		const Json data = notice.value_or(Json::object());
		CHECK(data.at("failed") ==
			Json{{"backend", "fake"}, {"device", "fake-1"}, {"reason", "fake-1 is temporarily unavailable"}});
		CHECK(data.at("device") == Json{{"backend", "dummy"}, {"id", "dummy"}, {"name", "Dummy device"}});
	}

	// With the fallback device default, the saved id is the fake backend's default device, so it isn't tried again as
	// the default fallback: still only twice, and the dummy device plays.
	{
		gnubase::engine::Engine settings(fakeBackends(true, state), dir.path());
		gnubase::engine::Client client(settings);
		call(client, "settings.set", {{"key", "audio.fallbackDevice"}, {"value", "default"}});
	}
	state->failOpens = 3;
	{
		gnubase::engine::Engine engine(fakeBackends(true, state), dir.path());
		std::ostringstream err;
		REQUIRE(setUpWindowedEngine(engine, Options{}, err));
		CHECK(state->failOpens == 1);
		CHECK_THAT(err.str(), ContainsSubstring("playing on the dummy device instead"));
	}
}

TEST_CASE(
	"the windowed app opens the audio device at the sample rate and block size audio.set remembered", "[integration]")
{
	const gnubase::test::TempDir dir;
	{
		gnubase::engine::Engine engine(fakeBackends(), dir.path());
		gnubase::engine::Client client(engine);
		call(client, "audio.setDevice", {{"backend", "fake"}});
		call(client, "audio.set", {{"sampleRate", 44100.0}, {"blockSize", 128}});
		call(client, "audio.setDevice", {{"backend", "fake"}, {"device", "fake-1"}, {"remember", true}});
	}
	{
		gnubase::engine::Engine engine(fakeBackends(), dir.path());
		std::ostringstream err;
		REQUIRE(setUpWindowedEngine(engine, Options{}, err));
		gnubase::engine::Client client(engine);
		const Json device = call(client, "audio.get").at("device");
		CHECK(device.at("id") == "fake-1");
		CHECK(device.at("sampleRate") == 44100.0);
		CHECK(device.at("blockSize") == 128);
	}
	{
		// The command line still wins over the remembered settings.
		gnubase::engine::Engine engine(fakeBackends(), dir.path());
		Options options;
		options.sampleRate = 48000.0;
		options.blockSize = 256;
		std::ostringstream err;
		REQUIRE(setUpWindowedEngine(engine, options, err));
		gnubase::engine::Client client(engine);
		const Json device = call(client, "audio.get").at("device");
		CHECK(device.at("sampleRate") == 48000.0);
		CHECK(device.at("blockSize") == 256);
	}
}

TEST_CASE("the windowed app starts on the dummy device if the device chosen last can't be opened", "[integration]")
{
	const gnubase::test::TempDir dir;
	const auto start = [&dir](const Options& options, std::string& errors)
	{
		auto engine = std::make_unique<gnubase::engine::Engine>(fakeBackends(), dir.path());
		std::ostringstream err;
		REQUIRE(setUpWindowedEngine(*engine, options, err));
		errors = err.str();
		return engine;
	};
	{
		gnubase::engine::Engine engine(fakeBackends(), dir.path());
		gnubase::engine::Client client(engine);
		call(client, "settings.set", {{"key", "audio.backend"}, {"value", "fake"}});
		call(client, "settings.set", {{"key", "audio.device"}, {"value", "fake-2"}}); // unplugged
	}
	std::string errors;
	auto engine = start(Options{}, errors);
	CHECK_THAT(errors, ContainsSubstring("cannot use the audio device (fake fake-2)"));
	CHECK_THAT(errors, ContainsSubstring("no device fake-2"));
	{
		gnubase::engine::Client client(*engine);
		const Json status = call(client, "audio.get");
		CHECK(status.at("device").at("backend") == "dummy");
		CHECK(status.at("running") == true);
		CHECK(status.at("failed") == Json{{"backend", "fake"}, {"device", "fake-2"}, {"reason", "no device fake-2"}});
		call(client, "transport.play");
		CHECK(moves(client));
		// The choice stays, for when the device is back.
		CHECK(call(client, "settings.get", {{"key", "audio.device"}}).at("value") == "fake-2");
		// A backend this build doesn't have, e.g. in settings copied from another OS.
		call(client, "settings.set", {{"key", "audio.backend"}, {"value", "coreaudio-elsewhere"}});
	}
	engine.reset();
	Options blocks; // the dummy device takes the command line's block size too
	blocks.blockSize = 128;
	engine = start(blocks, errors);
	{
		gnubase::engine::Client client(*engine);
		const Json status = call(client, "audio.get");
		CHECK(status.at("device").at("backend") == "dummy");
		CHECK(status.at("device").at("blockSize") == 128);
		CHECK(status.at("failed").at("backend") == "coreaudio-elsewhere");
	}

	// With the fallback device default, an unplugged interface plays on its backend's default device instead.
	{
		gnubase::engine::Client client(*engine);
		call(client, "settings.set", {{"key", "audio.backend"}, {"value", "fake"}});
		call(client, "settings.set", {{"key", "audio.fallbackDevice"}, {"value", "default"}});
	}
	engine.reset();
	engine = start(Options{}, errors);
	CHECK_THAT(errors, ContainsSubstring("cannot use the audio device (fake fake-2), playing on fake fake-1 instead"));
	{
		gnubase::engine::Client client(*engine);
		const Json status = call(client, "audio.get");
		CHECK(status.at("device").at("id") == "fake-1");
		CHECK(status.at("running") == true);
		CHECK(status.at("failed").at("device") == "fake-2");
		call(client, "settings.set", {{"key", "audio.fallbackDevice"}, {"value", "none"}});
		call(client, "settings.set", {{"key", "audio.backend"}, {"value", "coreaudio-elsewhere"}});
	}

	// --audio wins over the user's choice, and isn't saved.
	engine.reset();
	Options options;
	options.audio = "fake";
	engine = start(options, errors);
	CHECK(errors.empty());
	{
		gnubase::engine::Client client(*engine);
		const Json status = call(client, "audio.get");
		CHECK(status.at("device").at("id") == "fake-1");
		CHECK(status.at("running") == true);
		CHECK(call(client, "settings.get", {{"key", "audio.backend"}}).at("value") == "coreaudio-elsewhere");
	}

	// A backend given with --audio that can't be used falls back like a saved one.
	engine.reset();
	options.audio = "asio-from-another-pc";
	engine = start(options, errors);
	CHECK_THAT(errors, ContainsSubstring("cannot use the audio device (asio-from-another-pc ), playing on the dummy"));
	gnubase::engine::Client client(*engine);
	const Json status = call(client, "audio.get");
	CHECK(status.at("device").at("backend") == "dummy");
	CHECK(status.at("running") == true);
	CHECK(status.at("failed").at("backend") == "asio-from-another-pc");
}

TEST_CASE("the windowed app doesn't start if not even the dummy device opens", "[integration]")
{
	const gnubase::test::TempDir dir;
	gnubase::engine::Engine engine(fakeBackends(false), dir.path());
	{
		gnubase::engine::Client client(engine);
		call(client, "settings.set", {{"key", "audio.backend"}, {"value", "fake"}});
		call(client, "settings.set", {{"key", "audio.device"}, {"value", "fake-2"}}); // unplugged
	}
	std::ostringstream err;
	CHECK(!setUpWindowedEngine(engine, Options{}, err)); // so the app exits with g_exitSetup
	CHECK_THAT(err.str(), ContainsSubstring("gnubase: cannot set up the audio device: no device fake-2"));
	gnubase::engine::Client client(engine);
	CHECK(call(client, "audio.get").at("device").is_null());
}

TEST_CASE("headless runs and tests open the dummy device stopped, whatever the user chose", "[integration]")
{
	const gnubase::test::TempDir dir;
	gnubase::engine::Engine engine(fakeBackends(), dir.path());
	gnubase::engine::Client client(engine);
	call(client, "settings.set", {{"key", "audio.backend"}, {"value", "fake"}});
	std::ostringstream err;
	REQUIRE(setUpEngine(engine, Options{}, err));
	const Json status = call(client, "audio.get");
	CHECK(status.at("device").at("backend") == "dummy");
	CHECK(status.at("device").at("sampleRate") == 48000.0);
	CHECK(status.at("device").at("blockSize") == 256);
	CHECK(status.at("running") == false); // so audio.render renders offline
	CHECK(call(client, "audio.render", {{"frames", 256}}).at("position") == 256);
}

#ifdef GNUBASE_APP

namespace
{
	// Runs the gnubase executable with arguments, stdin from a file and stdout into one; returns its exit code.
	int runApp(const std::string& arguments, const std::filesystem::path& in, const std::filesystem::path& out)
	{
		const std::string command = "\"" + std::string(GNUBASE_APP) + "\" " + arguments + " < \"" + in.u8string() +
			"\" > \"" + out.u8string() + "\"";
		return gnubase::test::runCommand(command);
	}
}

TEST_CASE("the gnubase executable serves MCP on stdio in headless mode", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::string project = saveProject(dir);
	const auto in = dir.path() / "in.jsonl";
	const auto out = dir.path() / "out.jsonl";
	std::ofstream(in) << renderSession();

	CHECK(runApp("--headless --block-size 128 --project \"" + project + "\"", in, out) == g_exitOk);
	checkRendered(responses(gnubase::test::readText(out)));

	const auto script = writeScript(dir, "render.lua", g_renderScript);
	CHECK(runApp("--headless --script \"" + script.u8string() + "\"", in, out) == g_exitOk);
	CHECK_THAT(gnubase::test::readText(out), ContainsSubstring("peak 0.50"));

	const auto settings = dir.path() / "portable settings";
	const auto theme = writeScript(dir, "theme.lua", "gnubase.settings.set{key = 'ui.theme', value = 'dark'}\n");
	CHECK(runApp("--headless --settings \"" + settings.u8string() + "\" --script \"" + theme.u8string() + "\"", in,
			  out) == g_exitOk);
	CHECK(Json::parse(gnubase::test::readText(settings / "settings.json")).at("values").at("ui.theme") == "dark");

	CHECK(runApp("--no-such-option", in, out) == g_exitUsage);
	CHECK(runApp("--headless --project \"" + (dir.path() / "missing.dawproject").u8string() + "\"", in, out) ==
		g_exitSetup);
}

TEST_CASE("the gnubase executable takes paths with any characters for --settings and --script", "[integration]")
{
	const gnubase::test::TempDir dir;
	// The u with diaeresis is in the Western code pages, the two CJK characters in none of them.
	const auto folder = dir.path() / std::filesystem::u8path("Einstellungen \xc3\xbc \xe8\xa8\xad\xe5\xae\x9a");
	std::filesystem::create_directories(folder);
	const auto script = folder / "theme.lua";
	std::ofstream(script) << "gnubase.settings.set{key = 'ui.theme', value = 'dark'}\n";
	const auto in = dir.path() / "in.jsonl";
	const auto out = dir.path() / "out.jsonl";
	std::ofstream(in).flush();
	CHECK(runApp("--headless --settings \"" + (folder / "settings").u8string() + "\" --script \"" + script.u8string() +
				  "\"",
			  in, out) == g_exitOk);
	CHECK(Json::parse(gnubase::test::readText(folder / "settings" / "settings.json")).at("values").at("ui.theme") ==
		"dark");
}

TEST_CASE("the gnubase executable reports engine events to MCP clients on stdio", "[integration]")
{
	const gnubase::test::TempDir dir;
	const auto in = dir.path() / "in.jsonl";
	const auto out = dir.path() / "out.jsonl";
	const Json trackAdded = {{"names", {"track.added"}}};
	std::ofstream(in) << message(1, "initialize", {{"protocolVersion", "2025-06-18"}}) +
			callTool(2, "track_add", {{"type", "audio"}}) + callTool(3, "events_take", trackAdded) +
			callTool(4, "script_run", {{"code", "gnubase.track.add{type = 'instrument'}"}}) +
			callTool(5, "events_take", trackAdded) +
			callTool(6, "script_run", {{"code", "for i = 1, 1100 do gnubase.transport.locate{position = i} end"}}) +
			callTool(7, "events_take") + callTool(8, "events_take", {{"seconds", 0.2}});

	CHECK(runApp("--headless", in, out) == g_exitOk);
	const std::vector<Json> results = responses(gnubase::test::readText(out));
	const auto taken = [&results](size_t id) { return results.at(id).at("result").at("structuredContent"); };

	const Json own = taken(3).at("events"); // the session's own command
	REQUIRE(own.size() == 1);
	CHECK(own[0].at("data").at("track") == results[2].at("result").at("structuredContent").at("track"));
	const Json lua = taken(5).at("events"); // a command of another client, the Lua script
	REQUIRE(lua.size() == 1);
	CHECK(lua[0].at("data").at("track").at("type") == "instrument");

	// The queue keeps the newest 1000 events and counts the others.
	const Json full = taken(7);
	REQUIRE(full.at("events").size() == 1000);
	CHECK(full.at("dropped").get<int>() >= 100);
	CHECK(full.at("events").back().at("name") == "transport.changed");
	CHECK(full.at("events").back().at("data").at("position") == 1100);
	CHECK(taken(8).at("events").empty()); // after waiting 0.2 s
	CHECK(taken(8).at("dropped") == 0);
}

TEST_CASE("the gnubase executable runs a Lua test file and exits with code 4 when an assertion fails", "[integration]")
{
	const gnubase::test::TempDir dir;
	const auto in = writeScript(dir, "in.txt", "");
	const auto out = dir.path() / "out.txt";
	const auto script = writeScript(dir, "version.lua", R"(local test = gnubase.test
test.case("has a version", function() test.ok(gnubase.engine.version().version) end)
test.case("is version 0", function()
	test.equal(gnubase.engine.version().version, "0")
end)
)");
	CHECK(runApp("--headless --script \"" + script.u8string() + "\"", in, out) == g_exitScript);
	const std::string output = gnubase::test::readText(out); // Windows writes CRLF to stdout
	CHECK_THAT(output, ContainsSubstring("ok 1 - has a version"));
	CHECK_THAT(output, ContainsSubstring("not ok 2 - is version 0"));
	CHECK_THAT(output, ContainsSubstring("version.lua:4: expected \"0\", got \"" GNUBASE_VERSION "\""));
}
#endif
