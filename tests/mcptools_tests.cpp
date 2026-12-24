// SPDX-License-Identifier: GPL-3.0-or-later
// The tools for projects, tracks, parts and events, the transport and undo, used the way an MCP client uses them
// (#27): JSON-RPC requests as text, tool results back, and the project checked with project_get.
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/plugins/hostmanager.h"
#include "mcp/server.h"
#include "testutils/testutils.h"
#include "ui/renderer.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef GNUBASE_PLUGINHOST
#define GNUBASE_PLUGINHOST "gnubase-testpluginhost"
#endif

using Catch::Matchers::ContainsSubstring;
using gnubase::engine::Engine;
using gnubase::engine::Json;

namespace
{
	// An MCP client of an in-process server. Messages go through JSON text, as over a transport.
	class McpClient
	{
	public:
		explicit McpClient(Engine& engine) : m_server(engine)
		{
			const Json initialized = request("initialize",
				{{"protocolVersion", "2025-06-18"}, {"capabilities", Json::object()},
					{"clientInfo", {{"name", "gnubase-tests"}, {"version", "1"}}}});
			REQUIRE(initialized.contains("result"));
			CHECK(
				!m_server.handle(Json::parse(R"({"jsonrpc": "2.0", "method": "notifications/initialized"})"), m_session)
					.has_value());
		}

		// Calls a tool that must succeed; returns its result.
		Json call(const std::string& tool, const Json& arguments = Json::object())
		{
			const Json result = callTool(tool, arguments);
			INFO(tool << ": " << result.dump());
			REQUIRE(result.at("isError") == false);
			return result.value("structuredContent", Json::object());
		}

		// Calls a tool that must return a PNG picture.
		gnubase::ui::Image picture(const std::string& tool, const Json& arguments)
		{
			const Json result = callTool(tool, arguments);
			REQUIRE(result.at("isError") == false);
			const Json& content = result.at("content").at(0);
			CHECK(content.at("type") == "image");
			CHECK(content.at("mimeType") == "image/png");
			const std::optional<gnubase::ui::Image> image =
				gnubase::ui::decodePng(gnubase::test::fromBase64(content.at("data").get<std::string>()));
			REQUIRE(image.has_value());
			return image.value_or(gnubase::ui::Image());
		}

		// Calls a tool that must fail; returns why.
		std::string fails(const std::string& tool, const Json& arguments = Json::object())
		{
			const Json result = callTool(tool, arguments);
			INFO(tool << ": " << result.dump());
			REQUIRE(result.at("isError") == true);
			return result.at("content").at(0).at("text").get<std::string>();
		}

		Json project() { return call("project_get"); }

		// Takes the events since the last take, waiting up to seconds for the first event of the named ones.
		Json events(const Json& arguments = Json::object()) { return call("events_take", arguments).at("events"); }

		// Waits until an event of the name arrives and matches, 30 seconds at most.
		Json waitEvent(const std::string& name, const std::function<bool(const Json&)>& match = {})
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (std::chrono::steady_clock::now() < deadline)
			{
				const Json taken = events({{"names", Json::array({name})}, {"seconds", 25}});
				for (const Json& event : taken)
					if (!match || match(event.at("data")))
						return event;
			}
			INFO(name << " did not arrive");
			REQUIRE(false);
			return {};
		}

		// Waits for a background job to end, 30 seconds at most.
		Json waitJob(uint64_t job)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			for (;;)
			{
				const Json state = call("job_get", {{"job", job}}).at("job");
				if (state.at("state") != "running" || std::chrono::steady_clock::now() >= deadline)
					return state;
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}

	private:
		Json callTool(const std::string& tool, const Json& arguments)
		{
			const Json response = request("tools/call", {{"name", tool}, {"arguments", arguments}});
			INFO(tool << ": " << response.dump());
			REQUIRE(response.contains("result"));
			return response.at("result");
		}

		Json request(const std::string& method, const Json& params)
		{
			const std::string text =
				Json{{"jsonrpc", "2.0"}, {"id", ++m_id}, {"method", method}, {"params", params}}.dump();
			const std::optional<Json> response = m_server.handle(Json::parse(text), m_session);
			REQUIRE(response.has_value());
			return Json::parse(response.value_or(Json()).dump());
		}

		gnubase::mcp::Server m_server;
		std::string m_session;
		int m_id = 0;
	};

	std::vector<std::string> trackNames(const Json& project)
	{
		std::vector<std::string> names;
		for (const Json& track : project.at("tracks"))
			names.push_back(track.at("name").get<std::string>());
		return names;
	}

	int64_t idOf(const Json& object)
	{
		return object.at("id").get<int64_t>();
	}
}

TEST_CASE("MCP clients create, save and open projects", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine;
	McpClient mcp(engine);
	mcp.call("project_new");
	mcp.call("project_set", {{"name", "Demo"}});
	mcp.call("track_add", {{"type", "audio"}, {"name", "Vocals"}});
	const std::string path = (dir.path() / "demo.dawproject").u8string();
	mcp.call("project_save", {{"path", path}});
	CHECK(std::filesystem::exists(std::filesystem::u8path(path)));

	mcp.call("project_new");
	CHECK(mcp.project().at("name") == "Untitled");
	CHECK(mcp.project().at("tracks").empty());

	mcp.call("project_load", {{"path", path}});
	const Json project = mcp.project();
	CHECK(project.at("name") == "Demo");
	CHECK(trackNames(project) == std::vector<std::string>{"Vocals"});
	CHECK_THAT(mcp.fails("project_load", {{"path", (dir.path() / "missing.dawproject").u8string()}}),
		ContainsSubstring("missing.dawproject"));
}

TEST_CASE("MCP clients route MIDI sends to output ports", "[integration]")
{
	Engine engine;
	McpClient mcp(engine);
	const Json channel = mcp.call("track_add", {{"type", "midi"}}).at("channel").at("id");
	const Json changed = mcp.call("channel_set",
		{{"channel", channel},
			{"midiSends", {{"slots", {{{"effect", "chordGenerator"}, {"output", "dummy/out/Send"}}}}}}});
	CHECK(changed.at("channel").at("midiSends").at("slots")[0].at("output") == "dummy/out/Send");
}

TEST_CASE("MCP clients list, add, change, move and remove tracks", "[integration]")
{
	Engine engine;
	McpClient mcp(engine);
	const Json audio = mcp.call("track_add", {{"type", "audio"}});
	const Json folder = mcp.call("track_add", {{"type", "folder"}, {"name", "Drums"}});
	const Json midi = mcp.call("track_add", {{"type", "midi"}});
	CHECK(audio.at("channel").is_object());
	CHECK(folder.at("channel").is_null()); // folders get a channel only with groupChannel
	CHECK(trackNames(mcp.project()) == std::vector<std::string>{"Audio 01", "Drums", "MIDI 01"});

	const int64_t kick = idOf(audio.at("track"));
	const Json changed = mcp.call("track_set", {{"track", kick}, {"name", "Kick"}, {"timeBase", "linear"}});
	CHECK(changed.at("track").at("name") == "Kick");
	CHECK(changed.at("track").at("timeBase") == "linear");

	mcp.call("track_move", {{"track", kick}, {"parent", idOf(folder.at("track"))}, {"index", 0}});
	const Json moved = mcp.project();
	CHECK(trackNames(moved) == std::vector<std::string>{"Drums", "Kick", "MIDI 01"});
	CHECK(moved.at("tracks").at(1).at("parent") == idOf(folder.at("track")));

	mcp.call("track_remove", {{"track", idOf(midi.at("track"))}});
	CHECK(trackNames(mcp.project()) == std::vector<std::string>{"Drums", "Kick"});

	CHECK_THAT(mcp.fails("track_remove", {{"track", 999}}), ContainsSubstring("999"));
	CHECK_THAT(mcp.fails("track_add", {{"type", "nonsense"}}), ContainsSubstring("parameters.type"));
}

TEST_CASE("MCP clients add, change and remove MIDI parts, notes and controllers", "[integration]")
{
	Engine engine;
	McpClient mcp(engine);
	const int64_t track = idOf(mcp.call("track_add", {{"type", "instrument"}}).at("track"));
	const Json part =
		mcp.call("midiPart_add", {{"track", track}, {"position", 1920}, {"length", 3840}, {"name", "Verse"}})
			.at("part");
	const int64_t partId = idOf(part);
	CHECK(part.at("name") == "Verse");
	CHECK(part.at("position") == 1920);
	CHECK(mcp.call("midiPart_set", {{"part", partId}, {"length", 7680}}).at("part").at("length") == 7680);

	// Notes
	const Json notes = mcp.call("note_add",
							  {{"part", partId},
								  {"notes",
									  {{{"position", 0}, {"length", 480}, {"pitch", 60}, {"velocity", 1.0}},
										  {{"position", 480}, {"length", 480}, {"pitch", 64}, {"velocity", 0.0}}}}})
						   .at("notes");
	REQUIRE(notes.size() == 2);
	const Json changed =
		mcp.call("note_set", {{"part", partId}, {"notes", {{{"id", idOf(notes[0])}, {"pitch", 62}, {"length", 960}}}}})
			.at("notes");
	REQUIRE(changed.size() == 1);
	CHECK(changed[0].at("pitch") == 62);
	CHECK(changed[0].at("length") == 960);
	CHECK(changed[0].at("position") == 0);   // unchanged
	CHECK(changed[0].at("velocity") == 1.0); // unchanged
	mcp.call("note_remove", {{"part", partId}, {"notes", {idOf(notes[1])}}});
	Json stored = mcp.project().at("midiParts").at(0);
	REQUIRE(stored.at("notes").size() == 1);
	CHECK(stored.at("notes").at(0).at("pitch") == 62);

	// Controllers
	const Json controllers =
		mcp.call("controller_add",
			   {{"part", partId}, {"controllers", {{{"position", 0}, {"number", 7}, {"value", 1.0}}}}})
			.at("controllers");
	REQUIRE(controllers.size() == 1);
	const Json changedController =
		mcp.call("controller_set",
			   {{"part", partId}, {"controllers", {{{"id", idOf(controllers[0])}, {"number", 11}, {"value", 0.0}}}}})
			.at("controllers");
	CHECK(changedController.at(0).at("number") == 11);
	CHECK(changedController.at(0).at("value") == 0.0);
	CHECK(mcp.project().at("midiParts").at(0).at("controllers").at(0).at("number") == 11);
	mcp.call("controller_remove", {{"part", partId}, {"controllers", {idOf(controllers[0])}}});
	CHECK(mcp.project().at("midiParts").at(0).at("controllers").empty());

	mcp.call("midiPart_remove", {{"part", partId}});
	CHECK(mcp.project().at("midiParts").empty());
	CHECK_THAT(mcp.fails("note_set", {{"part", partId}, {"notes", Json::array()}}), ContainsSubstring("MIDI part"));
}

TEST_CASE("MCP clients add, change and remove audio events", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::filesystem::path file = dir.path() / "tone.wav";
	gnubase::test::writeWav(file, {std::vector<float>(48000, 0.25f), 1, 48000});
	Engine engine;
	McpClient mcp(engine);
	const int64_t track = idOf(mcp.call("track_add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track"));
	const int64_t media = idOf(mcp.call("media_add", {{"path", file.u8string()}}).at("media"));
	const int64_t clip = idOf(mcp.call("clip_add", {{"media", media}}).at("clip"));

	const Json event = mcp.call("audioEvent_add",
							  {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 100}, {"length", 1000}})
						   .at("event");
	CHECK(event.at("offset") == 100);
	CHECK(event.at("length") == 1000);
	const Json changed =
		mcp.call("audioEvent_set", {{"event", idOf(event)}, {"position", 4800}, {"length", 2000}}).at("event");
	CHECK(changed.at("position") == 4800);
	CHECK(changed.at("length") == 2000);
	CHECK(changed.at("offset") == 100);
	CHECK(mcp.project().at("audioEvents").size() == 1);

	mcp.fails("clip_remove", {{"clip", clip}}); // an audio event still uses it
	mcp.call("audioEvent_remove", {{"event", idOf(event)}});
	mcp.call("clip_remove", {{"clip", clip}});
	mcp.call("media_remove", {{"media", media}});
	const Json project = mcp.project();
	CHECK(project.at("audioEvents").empty());
	CHECK(project.at("clips").empty());
	CHECK(project.at("media").empty());
}

TEST_CASE("MCP clients add, change and remove automation lanes and points", "[integration]")
{
	Engine engine;
	McpClient mcp(engine);
	const int64_t track = idOf(mcp.call("track_add", {{"type", "audio"}}).at("track"));
	const Json lane = mcp.call("automationLane_add", {{"track", track}, {"target", {{"type", "volume"}}}}).at("lane");
	CHECK(lane.at("read") == true);
	const Json points =
		mcp.call("automationPoint_add",
			   {{"lane", idOf(lane)},
				   {"points",
					   {{{"position", 0}, {"value", -12.0}, {"shape", "step"}}, {{"position", 1920}, {"value", 0.0}}}}})
			.at("points");
	REQUIRE(points.size() == 2);
	const Json changed =
		mcp.call("automationPoint_set",
			   {{"lane", idOf(lane)}, {"points", {{{"id", idOf(points[0])}, {"shape", "curve"}, {"curve", 0.5}}}}})
			.at("points");
	CHECK(changed.at(0).at("shape") == "curve");
	CHECK(changed.at(0).at("curve") == 0.5);
	CHECK(mcp.call("automationLane_set", {{"lane", idOf(lane)}, {"read", false}}).at("lane").at("read") == false);
	CHECK_THAT(
		mcp.fails("automationPoint_add", {{"lane", idOf(lane)}, {"points", {{{"position", 0}, {"value", 7.0}}}}}),
		ContainsSubstring("value"));

	mcp.call("automationPoint_remove", {{"lane", idOf(lane)}, {"points", {idOf(points[1])}}});
	const Json lanes = mcp.call("automationLane_list", {{"track", track}}).at("lanes");
	REQUIRE(lanes.size() == 1);
	CHECK(lanes.at(0).at("points").size() == 1);
	CHECK(mcp.call("automation_set", {{"followsEvents", true}}).at("followsEvents") == true);
	mcp.call("automationLane_remove", {{"lane", idOf(lane)}});
	CHECK(mcp.project().at("automation").empty());
}

TEST_CASE("MCP clients list, get and set parameters; a lower volume renders lower", "[integration]")
{
	Engine engine;
	McpClient mcp(engine);
	mcp.call("audio_setDevice",
		{{"blockSize", 64}, {"captureSeconds", 1},
			{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
	const int64_t channel = idOf(mcp.call("track_add", {{"type", "audio"}}).at("channel"));
	mcp.call("channel_set", {{"channel", channel}, {"monitor", true}});
	const Json parameters = mcp.call("parameter_list", {{"channel", channel}}).at("parameters");
	REQUIRE(!parameters.empty());
	const Json volume = parameters.at(0).at("target");
	CHECK(volume == Json{{"type", "volume"}});
	const auto peak = [&mcp](int64_t start, int64_t frames)
	{
		return mcp.call("audio_analyze", {{"channels", {0}}, {"start", start}, {"frames", frames}})
			.at("channels")
			.at(0)
			.at("peak")
			.get<double>();
	};

	mcp.call("audio_render", {{"frames", 4800}});
	const Json changed =
		mcp.call("parameter_set", {{"channel", channel}, {"target", volume}, {"text", "-6 dB"}}).at("parameter");
	CHECK(changed.at("value") == -6.0);
	CHECK(changed.at("text") == "-6.00 dB");
	CHECK(mcp.call("parameter_get", {{"channel", channel}, {"target", volume}}).at("parameter") == changed);
	mcp.call("audio_render", {{"frames", 4800}});
	// After the fader's 5 ms glide the level is 6 dB lower.
	CHECK(std::abs((peak(4800 + 480, 4800 - 480) / peak(0, 4800)) - std::pow(10.0, -6.0 / 20.0)) < 1e-3);
	CHECK_THAT(mcp.fails("parameter_set", {{"channel", channel}, {"target", volume}, {"text", "loud"}}),
		ContainsSubstring("text"));
}

TEST_CASE("MCP clients list, insert and remove plugins, and automate a plugin parameter", "[integration]")
{
	Engine engine;
	McpClient mcp(engine);
	mcp.call(
		"audio_setDevice", {{"blockSize", 64}, {"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});

	// The plugin manager lists the built-in test effect, so an agent finds what plugin.insert takes.
	const Json plugins = mcp.call("plugins_get").at("plugins");
	const auto effect = std::find_if(
		plugins.begin(), plugins.end(), [](const Json& plugin) { return plugin.at("id") == "builtin:gainPan"; });
	REQUIRE(effect != plugins.end());
	CHECK(effect->at("kind") == "effect");

	// A reference render of the device input through the channel, without a plugin. The track counts in samples, so
	// the automation points below sit at sample positions.
	const Json track = mcp.call("track_add", {{"type", "audio"}, {"timeBase", "linear"}});
	const int64_t channel = idOf(track.at("channel"));
	mcp.call("channel_set", {{"channel", channel}, {"monitor", true}});
	const auto peak = [&mcp](int64_t start, int64_t frames)
	{
		return mcp.call("audio_analyze", {{"channels", {0}}, {"start", start}, {"frames", frames}})
			.at("channels")
			.at(0)
			.at("peak")
			.get<double>();
	};
	mcp.call("audio_render", {{"frames", 4800}});
	const double dry = peak(0, 4800);
	REQUIRE(dry > 0.1);

	// Insert the effect and wait until the audio engine runs it.
	const Json slot = mcp.call("plugin_insert", {{"channel", channel}, {"plugin", effect->at("id")}}).at("slot");
	const int64_t slotId = idOf(slot);
	CHECK(slot.at("plugin") == "builtin:gainPan");
	CHECK(slot.at("channel") == channel);
	CHECK(slot.at("index") == 0);
	for (int i = 0; i < 30000; ++i)
	{
		if (mcp.call("plugin_get", {{"slot", slotId}}).at("slot").at("status") == "active")
			break;
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	REQUIRE(mcp.call("plugin_get", {{"slot", slotId}}).at("slot").at("status") == "active");
	CHECK(mcp.call("plugin_list", {{"channel", channel}}).at("slots").size() == 1);
	mcp.call("audio_updatePlugins");

	// The slot's Gain is a parameter of the channel, named by its target; set it through MCP.
	const Json parameters = mcp.call("parameter_list", {{"channel", channel}}).at("parameters");
	const auto gain = std::find_if(parameters.begin(), parameters.end(),
		[slotId](const Json& parameter)
		{
			const Json& target = parameter.at("target");
			return target.at("type") == "plugin" && target.at("slot") == slotId && parameter.at("name") == "Gain";
		});
	REQUIRE(gain != parameters.end());
	const Json target = gain->at("target");
	const Json changed = mcp.call("parameter_set", {{"channel", channel}, {"target", target}, {"text", "-6 dB"}});
	CHECK(changed.at("parameter").at("value") == -6.0);
	CHECK(mcp.call("parameter_get", {{"channel", channel}, {"target", target}}).at("parameter") ==
		changed.at("parameter"));

	// The rendered output is 6 dB lower.
	const auto gainOf = [](double decibels) { return std::pow(10.0, decibels / 20.0); };
	mcp.call("audio_render", {{"frames", 4800}});
	CHECK(std::abs((peak(4800, 4800) / dry) - gainOf(-6.0)) < 1e-3);

	// Automate the Gain through a lane: 0 dB from the start, a step to -12 dB at sample 2400. On playback the plugin
	// follows the lane instead of its static -6 dB.
	const Json lane =
		mcp.call("automationLane_add", {{"track", idOf(track.at("track"))}, {"target", target}}).at("lane");
	CHECK(lane.at("target") == target);
	mcp.call("automationPoint_add",
		{{"lane", idOf(lane)},
			{"points",
				{{{"position", 0}, {"value", 0.0}, {"shape", "step"}},
					{{"position", 2400}, {"value", -12.0}, {"shape", "step"}}}}});
	CHECK(mcp.call("transport_play").at("playing") == true);
	mcp.call("audio_render", {{"frames", 4800}});
	mcp.call("transport_stop");
	CHECK(std::abs((peak(9600, 2400) / dry) - gainOf(0.0)) < 1e-3);
	CHECK(std::abs((peak(12000, 2400) / dry) - gainOf(-12.0)) < 1e-3);

	// Remove the slot again, and undo and redo the removal.
	mcp.call("plugin_remove", {{"slot", slotId}});
	CHECK(mcp.call("plugin_list", {{"channel", channel}}).at("slots").empty());
	mcp.call("history_undo");
	CHECK(mcp.call("plugin_list", {{"channel", channel}}).at("slots").size() == 1);
	mcp.call("history_redo");
	CHECK(mcp.call("plugin_list", {{"channel", channel}}).at("slots").empty());
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("MCP clients scan a hosted test plugin, use its presets and editor, and automate it", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	gnubase::engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	options.deadlines.realtimeMinimum = options.deadlines.offline;
	options.deadlines.realtimeMaximum = options.deadlines.offline;
	engine.pluginHosts().setExecutable(options.executable);
	engine.pluginHosts().setDeadlines(options.deadlines);
	McpClient mcp(engine);

	// A file holding the test format's gain plugin, scanned in a plugin host through MCP. The scan returns at once
	// and plugins.scanned reports what it found.
	const std::filesystem::path file = dir.path() / "gain.test";
	std::ofstream(file, std::ios::binary | std::ios::trunc) << "plugin";
	const Json started = mcp.call("plugins_scan", {{"paths", {file.u8string()}}, {"timeout", 30000}});
	CHECK(started.at("started") == true);
	const Json scanned = mcp.waitEvent("plugins.scanned").at("data");
	REQUIRE(scanned.at("plugins").size() == 1);
	CHECK(scanned.at("plugins").at(0).at("path") == file.u8string());
	CHECK(scanned.at("plugins").at(0).at("plugins") == Json::array({"test:gain"}));
	CHECK(scanned.at("blocklisted").empty());
	const Json plugins = mcp.call("plugins_get").at("plugins");
	const auto plugin =
		std::find_if(plugins.begin(), plugins.end(), [](const Json& each) { return each.at("id") == "test:gain"; });
	REQUIRE(plugin != plugins.end());
	CHECK(plugin->at("name") == "GNUbase Test Gain");
	CHECK(plugin->at("kind") == "effect");
	CHECK(mcp.call("plugins_info", {{"plugin", "test:gain"}}).at("instances") == 0);

	// A sine on the device input through an audio track, and the scanned effect in its slot.
	mcp.call(
		"audio_setDevice", {{"blockSize", 64}, {"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
	const Json track = mcp.call("track_add", {{"type", "audio"}, {"timeBase", "linear"}});
	const int64_t channel = idOf(track.at("channel"));
	mcp.call("channel_set", {{"channel", channel}, {"monitor", true}});
	const auto peak = [&mcp](int64_t start, int64_t frames)
	{
		return mcp.call("audio_analyze", {{"channels", {0}}, {"start", start}, {"frames", frames}})
			.at("channels")
			.at(0)
			.at("peak")
			.get<double>();
	};
	mcp.call("audio_render", {{"frames", 4800}});
	const double dry = peak(0, 4800);
	REQUIRE(dry > 0.1);

	const Json slot = mcp.call("plugin_insert", {{"channel", channel}, {"plugin", "test:gain"}}).at("slot");
	const int64_t slotId = idOf(slot);
	CHECK(slot.at("plugin") == "test:gain");
	CHECK(slot.at("name") == "GNUbase Test Gain");
	for (int i = 0; i < 30000; ++i)
	{
		if (mcp.call("plugin_get", {{"slot", slotId}}).at("slot").at("status") == "active")
			break;
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	REQUIRE(mcp.call("plugin_get", {{"slot", slotId}}).at("slot").at("status") == "active");
	mcp.call("audio_updatePlugins");

	// The hosted plugin reports its Gain, which parameter.list lists and parameter.get and parameter.set reach.
	Json target;
	for (int i = 0; i < 30000; ++i)
	{
		const Json parameters = mcp.call("parameter_list", {{"channel", channel}}).at("parameters");
		const auto gain = std::find_if(parameters.begin(), parameters.end(),
			[slotId](const Json& parameter)
			{
				const Json& each = parameter.at("target");
				return each.at("type") == "plugin" && each.at("slot") == slotId && parameter.at("name") == "Gain";
			});
		if (gain != parameters.end())
		{
			target = gain->at("target");
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	REQUIRE(!target.is_null());
	mcp.call("parameter_set", {{"channel", channel}, {"target", target}, {"value", -6.0}});
	CHECK(mcp.call("parameter_get", {{"channel", channel}, {"target", target}}).at("parameter").at("value") == -6.0);
	mcp.call("audio_render", {{"frames", 4800}});
	const auto gainOf = [](double decibels) { return std::pow(10.0, decibels / 20.0); };
	CHECK(std::abs((peak(4800, 4800) / dry) - gainOf(-6.0)) < 1e-3);

	// The plugin's presets: its three factory presets discovered in the background, and a user preset saved through
	// a job. The first plugin.presets starts discovery; plugin.presetsChanged announces when the list is ready.
	Json listed = mcp.call("plugin_presets", {{"slot", slotId}});
	while (listed.at("pending") == true)
	{
		mcp.waitEvent("plugin.presetsChanged",
			[](const Json& data) { return data.value("plugin", std::string()) == "test:gain"; });
		listed = mcp.call("plugin_presets", {{"slot", slotId}});
	}
	const Json factory = listed.at("presets");
	REQUIRE(factory.size() == 3);
	for (const Json& preset : factory)
	{
		CHECK(preset.at("source") == "plugin");
		CHECK(preset.at("factory") == true);
	}
	CHECK(factory.at(0).at("name") == "Unity");
	CHECK(factory.at(1).at("name") == "Loud");
	CHECK(factory.at(2).at("name") == "Quiet");

	const Json saving = mcp.call("plugin_savePreset", {{"slot", slotId}, {"name", "MCP Warm"}});
	const Json savedJob = mcp.waitJob(saving.at("job").at("id").get<uint64_t>());
	REQUIRE(savedJob.at("state") == "done");
	const std::string presetFile = savedJob.at("result").at("file").get<std::string>();
	CHECK((std::filesystem::path(presetFile).extension() == ".state"));
	CHECK(std::filesystem::is_regular_file(presetFile));
	const Json savedEvent = mcp.waitEvent("plugin.presetsChanged",
		[slotId](const Json& data) { return data.contains("slot") && data.at("slot") == slotId; });
	CHECK(savedEvent.at("data").at("name") == "MCP Warm");
	listed = mcp.call("plugin_presets", {{"slot", slotId}});
	const auto warm = std::find_if(listed.at("presets").begin(), listed.at("presets").end(),
		[](const Json& each) { return each.at("name") == "MCP Warm"; });
	REQUIRE(warm != listed.at("presets").end());
	CHECK(warm->at("source") == "user");

	// Loading presets through jobs: a factory preset sets Gain to 6 dB, and the user preset restores -6 dB.
	const Json loadingFactory =
		mcp.call("plugin_loadPreset", {{"slot", slotId}, {"name", "Loud"}, {"source", "plugin"}});
	REQUIRE(mcp.waitJob(loadingFactory.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(mcp.call("parameter_get", {{"channel", channel}, {"target", target}}).at("parameter").at("value") == 6.0);
	const Json loadingUser =
		mcp.call("plugin_loadPreset", {{"slot", slotId}, {"name", "MCP Warm"}, {"source", "user"}});
	REQUIRE(mcp.waitJob(loadingUser.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(mcp.call("parameter_get", {{"channel", channel}, {"target", target}}).at("parameter").at("value") == -6.0);
	mcp.call("plugin_removePreset", {{"slot", slotId}, {"name", "MCP Warm"}});
	CHECK(!std::filesystem::exists(presetFile));

	// Automate the Gain through a lane: 0 dB from the start, a step to -12 dB at sample 2400. On playback the plugin
	// follows the lane instead of its static -6 dB.
	const Json lane =
		mcp.call("automationLane_add", {{"track", idOf(track.at("track"))}, {"target", target}}).at("lane");
	mcp.call("automationPoint_add",
		{{"lane", idOf(lane)},
			{"points",
				{{{"position", 0}, {"value", 0.0}, {"shape", "step"}},
					{{"position", 2400}, {"value", -12.0}, {"shape", "step"}}}}});
	CHECK(mcp.call("transport_play").at("playing") == true);
	mcp.call("audio_render", {{"frames", 4800}});
	mcp.call("transport_stop");
	CHECK(std::abs((peak(9600, 2400) / dry) - gainOf(0.0)) < 1e-3);
	CHECK(std::abs((peak(12000, 2400) / dry) - gainOf(-12.0)) < 1e-3);

	// The editor opens and closes through jobs, with the fake editor's size from the plugin host.
	const Json opened = mcp.call("plugin_openEditor", {{"slot", slotId}, {"floating", true}, {"scale", 1.5}});
	const Json openedEvent =
		mcp.waitEvent("plugin.editorOpened", [slotId](const Json& data) { return data.at("slot") == slotId; });
	CHECK(openedEvent.at("data").at("floating") == true);
	CHECK(openedEvent.at("data").at("width") == 640);
	CHECK(openedEvent.at("data").at("height") == 480);
	CHECK(openedEvent.at("data").at("canResize") == true);
	const Json openJob = mcp.waitJob(opened.at("job").at("id").get<uint64_t>());
	REQUIRE(openJob.at("state") == "done");
	CHECK(openJob.at("result").at("slot") == slotId);
	CHECK(openJob.at("result").at("width") == 640);
	CHECK(openJob.at("result").at("height") == 480);

	const Json closed = mcp.call("plugin_closeEditor", {{"slot", slotId}});
	const Json closedEvent =
		mcp.waitEvent("plugin.editorClosed", [slotId](const Json& data) { return data.at("slot") == slotId; });
	CHECK(closedEvent.at("data").at("slot") == slotId);
	const Json closeJob = mcp.waitJob(closed.at("job").at("id").get<uint64_t>());
	REQUIRE(closeJob.at("state") == "done");
	CHECK(closeJob.at("result").at("slot") == slotId);

	// Removing the slot, and undo and redo of the removal.
	mcp.call("plugin_remove", {{"slot", slotId}});
	CHECK(mcp.call("plugin_list", {{"channel", channel}}).at("slots").empty());
	mcp.call("history_undo");
	CHECK(mcp.call("plugin_list", {{"channel", channel}}).at("slots").size() == 1);
	mcp.call("history_redo");
	CHECK(mcp.call("plugin_list", {{"channel", channel}}).at("slots").empty());
}

TEST_CASE(
	"MCP clients handle a hosted plugin that crashes or hangs, reload it and follow the blocklist", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	gnubase::engine::plugins::HostManager::Options options;
	options.executable = GNUBASE_PLUGINHOST;
	// A short offline deadline so a hanging block fails after a fraction of the default ten seconds; a test plugin
	// still answers a block far sooner.
	options.deadlines.offline = std::chrono::seconds(2);
	options.deadlines.realtimeMinimum = options.deadlines.offline;
	options.deadlines.realtimeMaximum = options.deadlines.offline;
	engine.pluginHosts().setExecutable(options.executable);
	engine.pluginHosts().setDeadlines(options.deadlines);
	McpClient mcp(engine);

	// One host process per plugin instance, so a plugin that crashes or hangs leaves the others alone.
	CHECK(mcp.call("pluginhost_setMode", {{"mode", "perInstance"}}).at("mode") == "perInstance");

	// The crash and hang test plugins are files whose scan crashes or hangs, so a host process creates each once to
	// make it known, as a plugin a host process created joins the known plugins.
	for (const char* id : {"test:crash", "test:hang"})
		engine.pluginHosts().load({id, "", "GNUbase"}).wait();
	const Json plugins = mcp.call("plugins_get").at("plugins");
	for (const char* id : {"test:crash", "test:hang"})
	{
		const auto found =
			std::find_if(plugins.begin(), plugins.end(), [id](const Json& each) { return each.at("id") == id; });
		REQUIRE(found != plugins.end());
	}

	mcp.call(
		"audio_setDevice", {{"blockSize", 64}, {"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
	const Json track = mcp.call("track_add", {{"type", "audio"}, {"timeBase", "linear"}});
	const int64_t channel = idOf(track.at("channel"));
	mcp.call("channel_set", {{"channel", channel}, {"monitor", true}});

	const auto insert = [&mcp, channel](const char* plugin)
	{
		const Json slot = mcp.call("plugin_insert", {{"channel", channel}, {"plugin", plugin}}).at("slot");
		const int64_t slotId = idOf(slot);
		CHECK(slot.at("plugin") == plugin);
		for (int i = 0; i < 30000; ++i)
		{
			if (mcp.call("plugin_get", {{"slot", slotId}}).at("slot").at("status") == "active")
				break;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		REQUIRE(mcp.call("plugin_get", {{"slot", slotId}}).at("slot").at("status") == "active");
		mcp.call("audio_updatePlugins");
		return slotId;
	};

	const auto findParameter = [&mcp, channel](int64_t slotId, const std::string& name)
	{
		Json target;
		for (int i = 0; i < 30000 && target.is_null(); ++i)
		{
			const Json parameters = mcp.call("parameter_list", {{"channel", channel}}).at("parameters");
			for (const Json& parameter : parameters)
			{
				const Json& each = parameter.at("target");
				if (each.at("type") == "plugin" && each.at("slot") == slotId && parameter.at("name") == name)
				{
					target = each;
					break;
				}
			}
			if (target.is_null())
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		REQUIRE(!target.is_null());
		return target;
	};

	const auto instanceFailed = [&mcp](uint64_t instance)
	{
		const Json hosts = mcp.call("pluginhost_get").at("hosts");
		for (const Json& host : hosts)
			for (const Json& entry : host.at("instances"))
				if (entry.at("instance").get<uint64_t>() == instance)
					return entry.at("failed").get<bool>();
		FAIL("instance " << instance << " is not in a host process");
		return false;
	};

	// The crash plugin: its state is saved with Crash off before it crashes, so reloading brings it back with the
	// saved state and it processes again.
	const int64_t crashSlot = insert("test:crash");
	const Json crashParameter = findParameter(crashSlot, "Crash");
	const Json copying = mcp.call("plugin_copySettings", {{"slot", crashSlot}});
	REQUIRE(mcp.waitJob(copying.at("job").at("id").get<uint64_t>()).at("state") == "done");

	mcp.call("parameter_set", {{"channel", channel}, {"target", crashParameter}, {"value", 1.0}});
	mcp.call("audio_render", {{"frames", 4800}});
	const Json crashed =
		mcp.waitEvent("plugin.failed", [](const Json& data) { return data.at("plugin") == "test:crash"; }).at("data");
	const uint64_t crashInstance = crashed.at("instance").get<uint64_t>();
	CHECK(crashed.at("reason") == "crashed");
	CHECK(crashed.at("repeat") == 1);
	CHECK(crashed.at("blocklisted") == false);
	CHECK(instanceFailed(crashInstance));
	// GNUbase keeps running while the plugin's host process is gone. Setting Crash back to off keeps the project's
	// static parameter from crashing the reloaded plugin again.
	CHECK(!mcp.call("engine_version").at("version").get<std::string>().empty());
	mcp.call("parameter_set", {{"channel", channel}, {"target", crashParameter}, {"value", 0.0}});

	REQUIRE(mcp.call("pluginhost_reload", {{"instance", crashInstance}}).at("instance") == crashInstance);
	const Json crashRecovered = mcp.waitEvent("plugin.recovered", [crashInstance](const Json& data)
									   { return data.at("instance") == crashInstance; })
									.at("data");
	CHECK(crashRecovered.at("plugin") == "test:crash");
	CHECK(!instanceFailed(crashInstance));
	// Crash is off again in the saved state it came back with, so the plugin processes instead of crashing.
	mcp.call("audio_render", {{"frames", 4800}});
	CHECK(!instanceFailed(crashInstance));
	CHECK(mcp.events({{"names", Json::array({"plugin.failed"})}}).empty());

	// The hang plugin: no state is saved for it, so a reload gives it the parameter values the engine last knew,
	// Hang on, and its first block hangs it again; the second failure puts it on the blocklist.
	const int64_t hangSlot = insert("test:hang");
	const Json hangParameter = findParameter(hangSlot, "Hang");
	mcp.call("parameter_set", {{"channel", channel}, {"target", hangParameter}, {"value", 1.0}});
	mcp.call("audio_render", {{"frames", 4800}});
	const Json hung =
		mcp.waitEvent("plugin.failed", [](const Json& data) { return data.at("plugin") == "test:hang"; }).at("data");
	const uint64_t hangInstance = hung.at("instance").get<uint64_t>();
	CHECK(hung.at("reason") == "hung");
	CHECK(hung.at("repeat") == 1);
	CHECK(hung.at("blocklisted") == false);
	CHECK(!mcp.call("engine_version").at("version").get<std::string>().empty());

	REQUIRE(mcp.call("pluginhost_reload", {{"instance", hangInstance}}).at("instance") == hangInstance);
	const Json hangRecovered = mcp.waitEvent("plugin.recovered",
									  [hangInstance](const Json& data) { return data.at("instance") == hangInstance; })
								   .at("data");
	CHECK(hangRecovered.at("plugin") == "test:hang");
	mcp.call("audio_render", {{"frames", 4800}});
	const Json hungAgain =
		mcp.waitEvent("plugin.failed", [hangInstance](const Json& data) { return data.at("instance") == hangInstance; })
			.at("data");
	CHECK(hungAgain.at("reason") == "hung");
	CHECK(hungAgain.at("repeat") == 2);
	CHECK(hungAgain.at("blocklisted") == true);
	const Json state = mcp.call("plugins_get");
	const auto blocked = std::find_if(state.at("blocklist").begin(), state.at("blocklist").end(),
		[](const Json& entry) { return entry.at("id") == "test:hang"; });
	REQUIRE(blocked != state.at("blocklist").end());
	CHECK(blocked->at("reason") == "hung");
	CHECK(std::none_of(state.at("blocklist").begin(), state.at("blocklist").end(),
		[](const Json& entry) { return entry.at("id") == "test:crash"; }));
	CHECK(!mcp.call("engine_version").at("version").get<std::string>().empty());
}
#endif

TEST_CASE("MCP clients play, stop, locate and cycle the transport", "[integration]")
{
	Engine engine;
	McpClient mcp(engine);
	mcp.call("audio_setDevice", {{"blockSize", 128}});
	Json state = mcp.call("transport_set", {{"left", 0}, {"right", 4800}, {"cycle", true}});
	CHECK(state.at("cycle") == true);
	CHECK(state.at("right") == 4800);

	CHECK(mcp.call("transport_play").at("playing") == true);
	mcp.call("audio_render", {{"frames", 10000}});
	CHECK(mcp.call("transport_get").at("position") == 400); // 10000 frames in a cycle of 4800
	state = mcp.call("transport_stop");
	CHECK(state.at("playing") == false);
	CHECK(state.at("position") == 400);
	CHECK(mcp.call("transport_toggle").at("playing") == true);
	CHECK(mcp.call("transport_toggle").at("playing") == false);

	CHECK(mcp.call("transport_locate", {{"position", 1234}}).at("position") == 1234);
	CHECK(mcp.call("transport_locate", {{"target", "rightLocator"}}).at("position") == 4800);
	state = mcp.call("transport_exchangeLocators");
	CHECK(state.at("left") == 4800);
	CHECK(state.at("right") == 0);
	mcp.fails("transport_locate", {{"target", "nowhere"}});
}

TEST_CASE("MCP clients add markers and navigate with them", "[integration]")
{
	// At 120 BPM and 48 kHz a quarter note is 1720320 ticks and 24000 samples.
	constexpr int64_t quarterTicks = 1720320;
	constexpr int64_t quarterSamples = 24000;
	Engine engine;
	McpClient mcp(engine);
	const int64_t track = idOf(mcp.call("track_add", {{"type", "marker"}}).at("track"));
	const Json intro = mcp.call("marker_add", {{"position", 0}, {"name", "Intro"}}).at("marker");
	CHECK(intro.at("track") == track);
	CHECK(intro.at("number") == 1);
	const Json verse =
		mcp.call("marker_add",
			   {{"type", "cycle"}, {"position", 4 * quarterTicks}, {"end", 8 * quarterTicks}, {"name", "Verse"}})
			.at("marker");
	const Json outro = mcp.call("marker_add", {{"position", 12 * quarterTicks}, {"name", "Outro"}}).at("marker");
	CHECK(outro.at("number") == 2);
	mcp.call("marker_set", {{"marker", idOf(outro)}, {"name", "End"}, {"position", 16 * quarterTicks}});
	const Json list = mcp.call("marker_list");
	REQUIRE(list.at("markers").size() == 3);
	CHECK(list.at("markers").at(2).at("name") == "End");
	CHECK(list.at("markers").at(2).at("positionSamples") == 16 * quarterSamples);

	// The commands key commands call: next and previous marker, marker N, cycle marker N to the locators.
	CHECK(mcp.call("marker_locateNext").at("position") == 4 * quarterSamples);
	CHECK(mcp.call("transport_get").at("position") == 4 * quarterSamples);
	CHECK(mcp.call("marker_locateNext").at("position") == 8 * quarterSamples); // the cycle marker's end
	CHECK(mcp.call("marker_locateNext").at("marker").at("name") == "End");
	CHECK(mcp.call("marker_locatePrevious").at("position") == 8 * quarterSamples);
	CHECK(mcp.call("marker_locate", {{"number", 1}}).at("marker").at("name") == "Intro");
	CHECK(mcp.call("transport_get").at("position") == 0);
	const Json locators = mcp.call("marker_setLocators", {{"number", 1}});
	CHECK(locators.at("left") == 4 * quarterSamples);
	CHECK(locators.at("right") == 8 * quarterSamples);
	CHECK(mcp.call("transport_get").at("right") == 8 * quarterSamples);
	const Json range = mcp.call("marker_range", {{"position", 10 * quarterSamples}});
	CHECK(range.at("start") == 8 * quarterSamples);
	CHECK(range.at("end") == 16 * quarterSamples);
	CHECK_THAT(mcp.fails("marker_locate", {{"number", 7}}), ContainsSubstring("7"));

	mcp.call("marker_remove", {{"markers", {idOf(verse)}}});
	CHECK(mcp.call("history_get").at("steps").back().at("action") == "Remove markers");
	mcp.call("history_undo");
	CHECK(mcp.project().at("markers").size() == 3);
	CHECK(mcp.project().at("activeMarkerTrack") == track);
}

TEST_CASE("MCP clients undo and redo, step by step and in transactions", "[integration]")
{
	Engine engine;
	McpClient mcp(engine);
	mcp.call("track_add", {{"type", "audio"}});
	mcp.call("track_add", {{"type", "midi"}});
	const Json history = mcp.call("history_get");
	CHECK(history.at("position") == 2);
	REQUIRE(history.at("steps").size() == 2);
	CHECK(history.at("steps").at(1).at("action") == "Add track");

	CHECK(mcp.call("history_undo").at("position") == 1);
	CHECK(trackNames(mcp.project()) == std::vector<std::string>{"Audio 01"});
	CHECK(mcp.call("history_redo").at("position") == 2);
	CHECK(trackNames(mcp.project()) == std::vector<std::string>{"Audio 01", "MIDI 01"});
	CHECK(mcp.call("history_undo", {{"steps", 2}}).at("position") == 0);
	CHECK(mcp.project().at("tracks").empty());

	// A transaction is one step; if a command in it fails, nothing changes.
	const Json add = {{"command", "track.add"}, {"parameters", {{"type", "audio"}}}};
	const Json results =
		mcp.call("history_transaction", {{"description", "Two tracks"}, {"commands", {add, add}}}).at("results");
	CHECK(results.size() == 2);
	CHECK(mcp.project().at("tracks").size() == 2);
	CHECK(mcp.call("history_get").at("steps").back().at("action") == "Two tracks");
	mcp.call("history_undo");
	CHECK(mcp.project().at("tracks").empty());
	const Json broken = {{"command", "track.add"}, {"parameters", {{"type", "nonsense"}}}};
	mcp.fails("history_transaction", {{"description", "Broken"}, {"commands", {add, broken}}});
	CHECK(mcp.project().at("tracks").empty());

	// Changed notes are undone too.
	const int64_t track = idOf(mcp.call("track_add", {{"type", "midi"}}).at("track"));
	const int64_t part =
		idOf(mcp.call("midiPart_add", {{"track", track}, {"position", 0}, {"length", 1920}}).at("part"));
	const Json note =
		mcp.call("note_add",
			   {{"part", part}, {"notes", {{{"position", 0}, {"length", 480}, {"pitch", 60}, {"velocity", 1.0}}}}})
			.at("notes")
			.at(0);
	mcp.call("note_set", {{"part", part}, {"notes", {{{"id", idOf(note)}, {"pitch", 67}}}}});
	CHECK(mcp.call("history_get").at("steps").back().at("action") == "Change notes");
	mcp.call("history_undo");
	CHECK(mcp.project().at("midiParts").at(0).at("notes").at(0).at("pitch") == 60);
}

namespace
{
	constexpr int64_t g_quarter = 1720320; // ticks; at the default 120 BPM a quarter note is 0.5 s, 24000 frames

	// The strongest frequencies of a captured channel's spectrum, lowest first.
	std::vector<double> frequencies(const Json& channel)
	{
		std::vector<double> result;
		for (const Json& peak : channel.at("spectrum").at("peaks"))
			result.push_back(peak.at("frequency").get<double>());
		std::sort(result.begin(), result.end());
		return result;
	}
}

// The goal of milestone M02: an MCP client creates a project, adds tracks, plays MIDI into an instrument and gets the
// rendered audio back. tests/lua/instrument.lua does the same from Lua.
TEST_CASE("MCP clients play MIDI into an instrument and get the rendered audio back", "[integration]")
{
	Engine engine;
	McpClient mcp(engine);
	mcp.call("project_new");
	mcp.call("audio_setDevice", {{"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 1}});

	// An instrument track playing the test synth, and a MIDI track that plays into it.
	const Json instrument = mcp.call("track_add", {{"type", "instrument"}});
	mcp.call("channel_set", {{"channel", idOf(instrument.at("channel"))}, {"instrument", "testSynth"}});
	const Json midi = mcp.call("track_add", {{"type", "midi"}});
	mcp.call("channel_set", {{"channel", idOf(midi.at("channel"))}, {"output", idOf(instrument.at("channel"))}});

	// A4 (440 Hz) on the instrument track and E5 (659.3 Hz) on the MIDI track, both for the first 0.25 s.
	for (const auto& [track, pitch] : {std::pair{instrument, 69}, std::pair{midi, 76}})
	{
		const Json part =
			mcp.call("midiPart_add", {{"track", idOf(track.at("track"))}, {"position", 0}, {"length", g_quarter}});
		mcp.call("note_add",
			{{"part", idOf(part.at("part"))},
				{"notes", {{{"position", 0}, {"length", g_quarter / 2}, {"pitch", pitch}, {"velocity", 1.0}}}}});
	}
	mcp.call("transport_play");
	mcp.call("audio_render", {{"frames", 24000}});

	// The rendered audio comes back as samples, and the analysis finds both notes.
	const std::vector<float> samples = mcp.call("audio_capture", {{"channel", 0}, {"start", 0}, {"frames", 12000}})
										   .at("samples")
										   .get<std::vector<float>>();
	REQUIRE(samples.size() == 12000);
	CHECK(*std::max_element(samples.begin(), samples.end()) > 0.1f);
	const Json playing = mcp.call("audio_analyze", {{"channels", {0}}, {"start", 0}, {"frames", 12000}, {"peaks", 2}});
	const std::vector<double> found = frequencies(playing.at("channels").at(0));
	REQUIRE(found.size() == 2);
	CHECK(std::abs(found[0] - 440.0) < 2.0);
	CHECK(std::abs(found[1] - 659.26) < 2.0);

	// The notes end at 0.25 s; after the synth's release the output is silent.
	const Json after = mcp.call("audio_analyze", {{"channels", {0}}, {"start", 16000}, {"frames", 8000}});
	CHECK(after.at("channels").at(0).at("peak").get<double>() < 1e-4);
}

// An MCP client sends MIDI into an instrument track and a MIDI track routed to it, and gets back what the instrument
// played, with its frame positions, and the rendered audio. tests/lua/midi.lua does the same from Lua.
TEST_CASE("MCP clients send MIDI into tracks and receive what the instrument played and the audio", "[integration]")
{
	Engine engine;
	McpClient mcp(engine);
	mcp.call("project_new");
	mcp.call("audio_setDevice", {{"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const int64_t synth = idOf(mcp.call("track_add", {{"type", "instrument"}}).at("channel"));
	mcp.call("channel_set", {{"channel", synth}, {"instrument", "testSynth"}});
	const int64_t midi = idOf(mcp.call("track_add", {{"type", "midi"}}).at("channel"));
	mcp.call("channel_set", {{"channel", midi}, {"output", synth}});

	// A4 (440 Hz) into the instrument track and E5 (659.3 Hz) into the MIDI track, from frame 1000 to 12000.
	for (const auto& [channel, pitch] : {std::pair{synth, 69}, std::pair{midi, 76}})
		mcp.call("midi_inject",
			{{"channel", channel},
				{"messages",
					{{{"position", 1000}, {"bytes", {0x90, pitch, 127}}},
						{{"position", 12000}, {"bytes", {0x80, pitch, 0}}}}}});
	mcp.call("audio_render", {{"frames", 24000}});

	// What the instrument played, with timestamps: at one frame the MIDI track's events come first.
	const auto played = [synth](int64_t position, int status, int pitch, int velocity)
	{ return Json{{"channel", synth}, {"position", position}, {"bytes", {status, pitch, velocity}}}; };
	const Json captured = mcp.call("midi_capture");
	CHECK(captured.at("captured") ==
		Json::array({played(1000, 0x90, 76, 127), played(1000, 0x90, 69, 127), played(12000, 0x80, 76, 0),
			played(12000, 0x80, 69, 0)}));
	CHECK(captured.at("dropped") == 0);

	// The rendered audio: silent before the notes, both pitches while they sound, silent after the release.
	const Json before = mcp.call("audio_analyze", {{"channels", {0}}, {"start", 0}, {"frames", 1000}});
	CHECK(before.at("channels").at(0).at("peak").get<double>() == 0.0);
	const Json playing =
		mcp.call("audio_analyze", {{"channels", {0}}, {"start", 1000}, {"frames", 11000}, {"peaks", 2}});
	const std::vector<double> found = frequencies(playing.at("channels").at(0));
	REQUIRE(found.size() == 2);
	CHECK(std::abs(found[0] - 440.0) < 2.0);
	CHECK(std::abs(found[1] - 659.26) < 2.0);
	const Json after = mcp.call("audio_analyze", {{"channels", {0}}, {"start", 16000}, {"frames", 8000}});
	CHECK(after.at("channels").at(0).at("peak").get<double>() < 1e-4);
}

TEST_CASE("MCP clients reset instruments through MIDI Reset", "[integration]")
{
	Engine engine;
	McpClient mcp(engine);
	mcp.call("audio_setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const int64_t synth = idOf(mcp.call("track_add", {{"type", "instrument"}}).at("channel"));
	mcp.call("channel_set", {{"channel", synth}, {"instrument", "testSynth"}});
	mcp.call("midi_reset");
	mcp.call("audio_render", {{"frames", 64}});
	const Json captured = mcp.call("midi_capture").at("captured");
	REQUIRE(captured.size() == 32);
	CHECK(captured[0].at("bytes") == Json::array({0xB0, 123, 0}));
	CHECK(captured[31].at("bytes") == Json::array({0xBF, 121, 0}));
}

#ifndef GNUBASE_NO_TEST_PLUGINS
namespace
{
	void useTestPluginHost(Engine& engine)
	{
		gnubase::engine::plugins::HostManager::Options options;
		options.executable = GNUBASE_PLUGINHOST;
		options.deadlines.realtimeMinimum = options.deadlines.offline;
		options.deadlines.realtimeMaximum = options.deadlines.offline;
		engine.pluginHosts().setExecutable(options.executable);
		engine.pluginHosts().setDeadlines(options.deadlines);
	}

	std::string scanTestPlugin(McpClient& mcp, const std::filesystem::path& file)
	{
		std::ofstream(file, std::ios::binary | std::ios::trunc) << "plugin";
		const Json started = mcp.call("plugins_scan", {{"paths", {file.u8string()}}, {"timeout", 30000}});
		CHECK(started.at("started") == true);
		const Json scanned = mcp.waitEvent("plugins.scanned").at("data");
		REQUIRE(scanned.at("plugins").size() == 1);
		CHECK(scanned.at("plugins").at(0).at("path") == file.u8string());
		const Json ids = scanned.at("plugins").at(0).at("plugins");
		REQUIRE(ids.size() == 1);
		return ids.at(0).get<std::string>();
	}

	Json waitInstrumentParameter(McpClient& mcp, int64_t channel, const std::string& name)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		for (;;)
		{
			mcp.call("audio_updatePlugins");
			const Json parameters = mcp.call("parameter_list", {{"channel", channel}}).at("parameters");
			const auto found = std::find_if(parameters.begin(), parameters.end(), [&name](const Json& parameter)
				{ return parameter.at("name") == name && parameter.at("target").at("type") == "instrument"; });
			if (found != parameters.end())
				return *found;
			if (std::chrono::steady_clock::now() >= deadline)
				return {};
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}

	Json channelOf(const Json& project, int64_t id)
	{
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == id)
				return channel;
		return {};
	}
}

TEST_CASE("MCP clients set a hosted instrument's parameters and play notes and MIDI into it", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	useTestPluginHost(engine);
	McpClient mcp(engine);
	mcp.call("project_new");
	mcp.call(
		"audio_setDevice", {{"sampleRate", 48000.0}, {"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 2}});
	REQUIRE(scanTestPlugin(mcp, dir.path() / "synth.test") == "test:synth");

	const Json track = mcp.call("track_add", {{"type", "instrument"}});
	const int64_t trackId = idOf(track.at("track"));
	const int64_t channel = idOf(track.at("channel"));
	mcp.call("channel_set", {{"channel", channel}, {"instrument", "test:synth"}});
	const Json volume = waitInstrumentParameter(mcp, channel, "Volume");
	REQUIRE(!volume.is_null());
	const Json& target = volume.at("target");
	CHECK(target == Json{{"type", "instrument"}, {"parameter", 1}});
	CHECK(volume.at("minimum") == -60.0);
	CHECK(volume.at("maximum") == 0.0);
	CHECK(volume.at("default") == -12.0);
	CHECK(volume.at("value") == -12.0);
	CHECK(volume.at("text") == "-12.000 dB");

	const Json set =
		mcp.call("parameter_set", {{"channel", channel}, {"target", target}, {"text", "-24 dB"}}).at("parameter");
	CHECK(set.at("value") == -24.0);
	CHECK(set.at("text") == "-24.000 dB");
	CHECK(mcp.call("parameter_get", {{"channel", channel}, {"target", target}}).at("parameter") == set);
	mcp.call("history_undo");
	CHECK(mcp.call("parameter_get", {{"channel", channel}, {"target", target}}).at("parameter").at("value") == -12.0);
	mcp.call("history_redo");
	CHECK(mcp.call("parameter_get", {{"channel", channel}, {"target", target}}).at("parameter") == set);
	const Json channelJson = channelOf(mcp.project(), channel);
	REQUIRE(!channelJson.is_null());
	CHECK(channelJson.at("instrument") == "test:synth");
	CHECK(channelJson.at("instrumentParameters") == Json::array({{{"parameter", 1}, {"value", -24.0}}}));

	// A note from the track's part and MIDI injected directly into it: A4 (440 Hz) and E5 (659.3 Hz).
	const Json part = mcp.call("midiPart_add", {{"track", trackId}, {"position", 0}, {"length", g_quarter}}).at("part");
	mcp.call("note_add",
		{{"part", idOf(part)},
			{"notes", {{{"position", 0}, {"length", g_quarter / 2}, {"pitch", 69}, {"velocity", 1.0}}}}});
	const auto injectE5 = [&mcp, channel](int64_t start)
	{
		mcp.call("midi_inject",
			{{"channel", channel},
				{"messages",
					{{{"position", start}, {"bytes", {0x90, 76, 127}}},
						{{"position", start + 11000}, {"bytes", {0x80, 76, 0}}}}}});
	};
	injectE5(1000);
	mcp.call("transport_play");
	mcp.call("audio_render", {{"frames", 24000}});
	mcp.call("transport_stop");
	const auto peak = [&mcp](int64_t start, int64_t frames)
	{
		return mcp.call("audio_analyze", {{"channels", {0}}, {"start", start}, {"frames", frames}})
			.at("channels")
			.at(0)
			.at("peak")
			.get<double>();
	};
	const Json playing = mcp.call("audio_analyze", {{"channels", {0}}, {"start", 0}, {"frames", 12000}, {"peaks", 2}});
	const std::vector<double> found = frequencies(playing.at("channels").at(0));
	REQUIRE(found.size() == 2);
	CHECK(std::abs(found[0] - 440.0) < 2.0);
	CHECK(std::abs(found[1] - 659.26) < 2.0);
	const Json captured = mcp.call("midi_capture").at("captured");
	const auto played = [&captured](int status, int pitch)
	{
		return std::any_of(captured.begin(), captured.end(),
			[status, pitch](const Json& event)
			{
				const Json& bytes = event.at("bytes");
				return bytes.size() >= 2 && bytes.at(0) == status && bytes.at(1) == pitch;
			});
	};
	CHECK(played(0x90, 69));
	CHECK(played(0x90, 76));

	// The same notes at 0 dB render 24 dB louder, so the parameter set over MCP reaches the hosted synth.
	const double quiet = peak(0, 12000);
	mcp.call("parameter_set", {{"channel", channel}, {"target", target}, {"value", 0.0}});
	mcp.call("transport_locate", {{"position", 0}});
	injectE5(25000);
	mcp.call("transport_play");
	mcp.call("audio_render", {{"frames", 24000}});
	mcp.call("transport_stop");
	const double loud = peak(24000, 12000);
	REQUIRE(quiet > 0.001);
	REQUIRE(loud > quiet);
	CHECK(std::abs((quiet / loud) - std::pow(10.0, -24.0 / 20.0)) < 1e-3);
}

TEST_CASE("MCP clients save and load a hosted instrument's parameters and state", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "instrument-state.dawproject").u8string();
	int64_t channel = 0;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings-save");
		useTestPluginHost(engine);
		McpClient mcp(engine);
		mcp.call("project_new");
		mcp.call("audio_setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 1}});
		REQUIRE(scanTestPlugin(mcp, dir.path() / "synth.test") == "test:synth");
		const Json track = mcp.call("track_add", {{"type", "instrument"}});
		channel = idOf(track.at("channel"));
		mcp.call("channel_set", {{"channel", channel}, {"instrument", "test:synth"}});
		const Json volume = waitInstrumentParameter(mcp, channel, "Volume");
		REQUIRE(!volume.is_null());
		mcp.call("parameter_set", {{"channel", channel}, {"target", volume.at("target")}, {"value", -6.0}});
		mcp.call("project_save", {{"path", file}});
	}

	// The saved native entry gets the test synth's state blob for Volume -24 dB and Release 30 ms, with no set
	// parameter values on top.
	std::vector<uint8_t> state;
	const auto append = [&state](const auto& value)
	{
		const size_t at = state.size();
		state.resize(at + sizeof(value));
		std::memcpy(state.data() + at, &value, sizeof(value));
	};
	append(uint32_t{0x50544247U});
	append(uint32_t{2});
	append(uint32_t{1});
	append(-24.0);
	append(uint32_t{2});
	append(30.0);
	const std::string encoded = gnubase::engine::toBase64(state);
	{
		auto entries = gnubase::test::readZip(file);
		Json extension = Json::parse(entries.at("gnubase.json"));
		bool found = false;
		for (Json& each : extension.at("project").at("channels"))
			if (each.at("id") == channel)
			{
				each["instrumentParameters"] = Json::array();
				each["instrumentState"] = encoded;
				found = true;
			}
		REQUIRE(found);
		entries["gnubase.json"] = extension.dump();
		gnubase::test::writeZip(file, entries);
	}

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings-load");
	useTestPluginHost(engine);
	McpClient mcp(engine);
	mcp.call(
		"audio_setDevice", {{"sampleRate", 48000.0}, {"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 1}});
	REQUIRE(scanTestPlugin(mcp, dir.path() / "synth.test") == "test:synth");
	mcp.call("project_load", {{"path", file}});
	const Json volume = waitInstrumentParameter(mcp, channel, "Volume");
	REQUIRE(!volume.is_null());
	CHECK(volume.at("value") == -24.0);
	CHECK(volume.at("text") == "-24.000 dB");
	const Json release = waitInstrumentParameter(mcp, channel, "Release");
	REQUIRE(!release.is_null());
	CHECK(release.at("value") == 30.0);
	const Json channelJson = channelOf(mcp.project(), channel);
	REQUIRE(!channelJson.is_null());
	CHECK(channelJson.at("instrument") == "test:synth");
	CHECK(channelJson.at("instrumentState") == encoded);
}

TEST_CASE("MCP clients list, load, save, step and remove a hosted instrument's presets", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	useTestPluginHost(engine);
	McpClient mcp(engine);
	mcp.call("project_new");
	mcp.call(
		"audio_setDevice", {{"sampleRate", 48000.0}, {"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 1}});
	REQUIRE(scanTestPlugin(mcp, dir.path() / "synth.test") == "test:synth");

	const Json track = mcp.call("track_add", {{"type", "instrument"}});
	const int64_t channel = idOf(track.at("channel"));
	mcp.call("channel_set", {{"channel", channel}, {"instrument", "test:synth"}});
	const Json volume = waitInstrumentParameter(mcp, channel, "Volume");
	const Json release = waitInstrumentParameter(mcp, channel, "Release");
	REQUIRE(!volume.is_null());
	REQUIRE(!release.is_null());
	const int64_t volumeId = volume.at("target").at("parameter").get<int64_t>();
	const int64_t releaseId = release.at("target").at("parameter").get<int64_t>();
	CHECK(volume.at("value") == -12.0);
	CHECK(release.at("value") == 20.0);
	const auto waitValue = [&mcp, channel](int64_t parameter, double expected)
	{
		const Json target = {{"type", "instrument"}, {"parameter", parameter}};
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (std::chrono::steady_clock::now() < deadline)
		{
			mcp.call("audio_updatePlugins");
			const Json parameters = mcp.call("parameter_list", {{"channel", channel}}).at("parameters");
			for (const Json& each : parameters)
				if (each.at("target") == target && each.at("value") == expected)
					return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return false;
	};

	// The test synth's two factory presets, discovered in the background; the hosted instrument slot is its channel.
	Json listed = mcp.call("plugin_presets", {{"slot", channel}});
	while (listed.at("pending") == true)
	{
		mcp.waitEvent("plugin.presetsChanged",
			[](const Json& data) { return data.value("plugin", std::string()) == "test:synth"; });
		listed = mcp.call("plugin_presets", {{"slot", channel}});
	}
	const Json factory = listed.at("presets");
	REQUIRE(factory.size() == 2);
	CHECK(factory.at(0).at("name") == "Bright");
	CHECK(factory.at(0).at("key") == "bright");
	CHECK(factory.at(0).at("category") == "Synth");
	CHECK(factory.at(0).at("source") == "plugin");
	CHECK(factory.at(0).at("factory") == true);
	CHECK(factory.at(1).at("name") == "Soft");
	CHECK(factory.at(1).at("source") == "plugin");

	// Loading a factory preset through a job updates the reported values in one undo step that undoes and redoes.
	const Json loading = mcp.call("plugin_loadPreset", {{"slot", channel}, {"name", "Soft"}, {"source", "plugin"}});
	const Json loadedJob = mcp.waitJob(loading.at("job").at("id").get<uint64_t>());
	REQUIRE(loadedJob.at("state") == "done");
	CHECK(loadedJob.at("result").at("channel").at("id") == channel);
	REQUIRE(waitValue(volumeId, -24.0));
	REQUIRE(waitValue(releaseId, 400.0));
	CHECK(mcp.call("history_get").at("steps").back().at("action") == "Load plugin preset");
	mcp.call("history_undo");
	REQUIRE(waitValue(volumeId, -12.0));
	REQUIRE(waitValue(releaseId, 20.0));
	mcp.call("history_redo");
	REQUIRE(waitValue(volumeId, -24.0));
	REQUIRE(waitValue(releaseId, 400.0));

	// Saving the live state as a user preset with an attribute, then finding it in the list.
	const Json saving = mcp.call(
		"plugin_savePreset", {{"slot", channel}, {"name", "MCP Soft"}, {"attributes", {{"category", "Synth"}}}});
	const Json savedJob = mcp.waitJob(saving.at("job").at("id").get<uint64_t>());
	REQUIRE(savedJob.at("state") == "done");
	CHECK(savedJob.at("result").at("name") == "MCP Soft");
	const std::string presetFile = savedJob.at("result").at("file").get<std::string>();
	CHECK((std::filesystem::path(presetFile).extension() == ".state"));
	REQUIRE(std::filesystem::is_regular_file(presetFile));
	const Json savedEvent = mcp.waitEvent("plugin.presetsChanged",
		[channel](const Json& data)
		{
			return data.contains("slot") && data.at("slot") == channel &&
				data.value("name", std::string()) == "MCP Soft";
		});
	CHECK(savedEvent.at("data").at("slot") == channel);
	listed = mcp.call("plugin_presets", {{"slot", channel}});
	REQUIRE(listed.at("pending") == false);
	const Json withUser = listed.at("presets");
	REQUIRE(withUser.size() == 3);
	CHECK(withUser.at(2).at("name") == "MCP Soft");
	CHECK(withUser.at(2).at("source") == "user");
	CHECK(withUser.at(2).at("factory") == false);
	CHECK(withUser.at(2).at("user") == true);
	CHECK(withUser.at(2).at("attributes") == Json{{"category", "Synth"}});

	// Loading the factory preset Bright, then the user preset by name, and undoing and redoing the user load.
	const Json loadingBright =
		mcp.call("plugin_loadPreset", {{"slot", channel}, {"name", "Bright"}, {"source", "plugin"}});
	REQUIRE(mcp.waitJob(loadingBright.at("job").at("id").get<uint64_t>()).at("state") == "done");
	REQUIRE(waitValue(volumeId, -6.0));
	REQUIRE(waitValue(releaseId, 20.0));
	const Json loadingUser =
		mcp.call("plugin_loadPreset", {{"slot", channel}, {"name", "MCP Soft"}, {"source", "user"}});
	const Json userJob = mcp.waitJob(loadingUser.at("job").at("id").get<uint64_t>());
	REQUIRE(userJob.at("state") == "done");
	CHECK(userJob.at("result").at("channel").at("id") == channel);
	REQUIRE(waitValue(volumeId, -24.0));
	REQUIRE(waitValue(releaseId, 400.0));
	CHECK(mcp.call("history_get").at("steps").back().at("action") == "Load plugin preset");
	mcp.call("history_undo");
	REQUIRE(waitValue(volumeId, -6.0));
	REQUIRE(waitValue(releaseId, 20.0));
	mcp.call("history_redo");
	REQUIRE(waitValue(volumeId, -24.0));
	REQUIRE(waitValue(releaseId, 400.0));

	// Stepping from the last preset in the list wraps round to the first factory preset.
	const Json stepping = mcp.call("plugin_stepPreset", {{"slot", channel}, {"direction", 1}});
	const Json stepJob = mcp.waitJob(stepping.at("job").at("id").get<uint64_t>());
	REQUIRE(stepJob.at("state") == "done");
	CHECK(stepJob.at("result").at("channel").at("id") == channel);
	REQUIRE(waitValue(volumeId, -6.0));
	REQUIRE(waitValue(releaseId, 20.0));

	// Removing the user preset deletes its file, announces it and leaves the factory presets.
	const Json removed = mcp.call("plugin_removePreset", {{"slot", channel}, {"name", "MCP Soft"}});
	CHECK(removed.at("name") == "MCP Soft");
	CHECK(!std::filesystem::exists(presetFile));
	const Json removedEvent = mcp.waitEvent("plugin.presetsChanged",
		[channel](const Json& data)
		{
			return data.contains("slot") && data.at("slot") == channel &&
				data.value("name", std::string()) == "MCP Soft";
		});
	CHECK(removedEvent.at("data").at("slot") == channel);
	CHECK(mcp.call("plugin_presets", {{"slot", channel}}).at("presets").size() == 2);
	CHECK_THAT(mcp.fails("plugin_removePreset", {{"slot", channel}, {"name", "MCP Soft"}}),
		ContainsSubstring("no plugin preset"));
}

TEST_CASE("MCP clients drive hosted effect and instrument editors and follow editor state", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	useTestPluginHost(engine);
	McpClient mcp(engine);
	mcp.call("project_new");
	mcp.call("audio_setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 64},
			{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.1}}}}}});
	REQUIRE(scanTestPlugin(mcp, dir.path() / "synth.test") == "test:synth");
	REQUIRE(scanTestPlugin(mcp, dir.path() / "editor.test") == "test:editor");

	const auto waitActive = [&mcp](int64_t slot)
	{
		for (int i = 0; i < 30000; ++i)
		{
			if (mcp.call("plugin_get", {{"slot", slot}}).at("slot").at("status") == "active")
				return;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		FAIL("slot " << slot << " never became active");
	};
	const auto pluginParameter = [&mcp](int64_t channel, int64_t slot, const std::string& name)
	{
		for (int i = 0; i < 30000; ++i)
		{
			const Json parameters = mcp.call("parameter_list", {{"channel", channel}}).at("parameters");
			const auto found = std::find_if(parameters.begin(), parameters.end(),
				[slot, &name](const Json& parameter)
				{
					const Json& target = parameter.at("target");
					return target.at("type") == "plugin" && target.at("slot") == slot && parameter.at("name") == name;
				});
			if (found != parameters.end())
				return found->at("target");
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return Json();
	};
	const auto waitEditorEvent = [&mcp](const std::string& name, int64_t slot)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (std::chrono::steady_clock::now() < deadline)
		{
			mcp.call("audio_updatePlugins");
			for (const Json& event : mcp.events({{"names", Json::array({name})}}))
				if (event.at("data").at("slot") == slot)
					return event.at("data");
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		throw std::runtime_error(name + " did not arrive");
	};

	// A hosted effect whose editor asks its host for a new size, visibility and to close itself (test:editor).
	const Json effectTrack = mcp.call("track_add", {{"type", "audio"}});
	const int64_t effectChannel = idOf(effectTrack.at("channel"));
	mcp.call("channel_set", {{"channel", effectChannel}, {"monitor", true}});
	const int64_t effectSlot =
		idOf(mcp.call("plugin_insert", {{"channel", effectChannel}, {"plugin", "test:editor"}}).at("slot"));
	waitActive(effectSlot);
	mcp.call("audio_updatePlugins");

	const Json opened = mcp.call("plugin_openEditor", {{"slot", effectSlot}, {"floating", true}, {"scale", 1.25}});
	const Json openedEvent = waitEditorEvent("plugin.editorOpened", effectSlot);
	CHECK(openedEvent.at("slot") == effectSlot);
	CHECK(openedEvent.at("floating") == true);
	CHECK(openedEvent.at("width") == 640);
	CHECK(openedEvent.at("height") == 480);
	CHECK(openedEvent.at("canResize") == true);
	CHECK(openedEvent.at("shown") == true);
	const Json openJob = mcp.waitJob(opened.at("job").at("id").get<uint64_t>());
	REQUIRE(openJob.at("state") == "done");
	CHECK(openJob.at("result") == openedEvent);

	const Json resized = mcp.call("plugin_resizeEditor", {{"slot", effectSlot}, {"width", 801}, {"height", 601}});
	const Json resizedEvent = waitEditorEvent("plugin.editorResized", effectSlot);
	CHECK(resizedEvent.at("width") == 816);
	CHECK(resizedEvent.at("height") == 608);
	const Json resizeJob = mcp.waitJob(resized.at("job").at("id").get<uint64_t>());
	REQUIRE(resizeJob.at("state") == "done");
	CHECK(resizeJob.at("result") == resizedEvent);

	// Editor state the plugin asks its host for through HostGui: resize, hide, show and close.
	const Json request = pluginParameter(effectChannel, effectSlot, "Request");
	const Json width = pluginParameter(effectChannel, effectSlot, "Width");
	const Json height = pluginParameter(effectChannel, effectSlot, "Height");
	const Json destroyed = pluginParameter(effectChannel, effectSlot, "Destroyed");
	REQUIRE(!request.is_null());
	REQUIRE(!width.is_null());
	REQUIRE(!height.is_null());
	REQUIRE(!destroyed.is_null());
	const auto ask = [&mcp, effectChannel](const Json& target, double value)
	{
		mcp.call("parameter_set", {{"channel", effectChannel}, {"target", target}, {"value", value}});
		mcp.call("audio_render", {{"frames", 64}});
	};
	ask(width, 801.0);
	ask(height, 601.0);
	ask(request, 1.0);
	const Json hostResized = waitEditorEvent("plugin.editorResized", effectSlot);
	CHECK(hostResized.at("width") == 801);
	CHECK(hostResized.at("height") == 601);

	ask(request, 3.0);
	CHECK(waitEditorEvent("plugin.editorHidden", effectSlot).at("slot") == effectSlot);
	// Opening an editor the plugin hid is a no-op that answers its current state without an event.
	const Json reopenedHidden = mcp.call("plugin_openEditor", {{"slot", effectSlot}});
	const Json hiddenJob = mcp.waitJob(reopenedHidden.at("job").at("id").get<uint64_t>());
	REQUIRE(hiddenJob.at("state") == "done");
	CHECK(hiddenJob.at("result").at("width") == 801);
	CHECK(hiddenJob.at("result").at("height") == 601);
	CHECK(hiddenJob.at("result").at("shown") == false);
	CHECK(mcp.events({{"names", Json::array({"plugin.editorOpened"})}}).empty());

	ask(request, 2.0);
	CHECK(waitEditorEvent("plugin.editorShown", effectSlot).at("slot") == effectSlot);

	// The plugin closes its own editor; closing the closed editor again is a no-op without an event.
	ask(destroyed, 0.0);
	ask(request, 4.0);
	CHECK(waitEditorEvent("plugin.editorClosed", effectSlot).at("slot") == effectSlot);
	const Json closedAgain = mcp.call("plugin_closeEditor", {{"slot", effectSlot}});
	const Json closeJob = mcp.waitJob(closedAgain.at("job").at("id").get<uint64_t>());
	REQUIRE(closeJob.at("state") == "done");
	CHECK(closeJob.at("result").at("slot") == effectSlot);
	CHECK(mcp.events({{"names", Json::array({"plugin.editorClosed"})}}).empty());

	// A hosted instrument's slot is its channel's id: open, resize and close its editor through MCP.
	const Json instrumentTrack = mcp.call("track_add", {{"type", "instrument"}});
	const int64_t instrumentChannel = idOf(instrumentTrack.at("channel"));
	mcp.call("channel_set", {{"channel", instrumentChannel}, {"instrument", "test:synth"}});
	const Json volume = waitInstrumentParameter(mcp, instrumentChannel, "Volume");
	REQUIRE(!volume.is_null());

	const Json instrumentOpened =
		mcp.call("plugin_openEditor", {{"slot", instrumentChannel}, {"floating", false}, {"scale", 1.5}});
	const Json instrumentOpenedEvent = waitEditorEvent("plugin.editorOpened", instrumentChannel);
	CHECK(instrumentOpenedEvent.at("slot") == instrumentChannel);
	CHECK(instrumentOpenedEvent.at("floating") == false);
	CHECK(instrumentOpenedEvent.at("width") == 640);
	CHECK(instrumentOpenedEvent.at("height") == 480);
	CHECK(instrumentOpenedEvent.at("canResize") == true);
	const Json instrumentOpenJob = mcp.waitJob(instrumentOpened.at("job").at("id").get<uint64_t>());
	REQUIRE(instrumentOpenJob.at("state") == "done");
	CHECK(instrumentOpenJob.at("result") == instrumentOpenedEvent);

	const Json instrumentResized =
		mcp.call("plugin_resizeEditor", {{"slot", instrumentChannel}, {"width", 700}, {"height", 500}});
	const Json instrumentResizedEvent = waitEditorEvent("plugin.editorResized", instrumentChannel);
	CHECK(instrumentResizedEvent.at("width") == 704);
	CHECK(instrumentResizedEvent.at("height") == 512);
	const Json instrumentResizeJob = mcp.waitJob(instrumentResized.at("job").at("id").get<uint64_t>());
	REQUIRE(instrumentResizeJob.at("state") == "done");
	CHECK(instrumentResizeJob.at("result") == instrumentResizedEvent);

	const Json instrumentClosed = mcp.call("plugin_closeEditor", {{"slot", instrumentChannel}});
	const Json instrumentClosedEvent = waitEditorEvent("plugin.editorClosed", instrumentChannel);
	CHECK(instrumentClosedEvent.at("slot") == instrumentChannel);
	const Json instrumentCloseJob = mcp.waitJob(instrumentClosed.at("job").at("id").get<uint64_t>());
	REQUIRE(instrumentCloseJob.at("state") == "done");
	CHECK(instrumentCloseJob.at("result").at("slot") == instrumentChannel);

	// Resizing its closed editor fails, and a channel without a hosted instrument has no editor slot.
	const Json refusedResize =
		mcp.call("plugin_resizeEditor", {{"slot", instrumentChannel}, {"width", 640}, {"height", 480}});
	const Json refusedJob = mcp.waitJob(refusedResize.at("job").at("id").get<uint64_t>());
	CHECK(refusedJob.at("state") == "failed");
	CHECK(refusedJob.at("error") == "the slot's editor isn't open");

	// Opening the instrument's editor again and loading another instrument closes it once.
	const Json reopenedInstrument =
		mcp.call("plugin_openEditor", {{"slot", instrumentChannel}, {"floating", true}, {"scale", 1.0}});
	const Json reopenedEvent = waitEditorEvent("plugin.editorOpened", instrumentChannel);
	CHECK(reopenedEvent.at("floating") == true);
	REQUIRE(mcp.waitJob(reopenedInstrument.at("job").at("id").get<uint64_t>()).at("state") == "done");
	mcp.call("channel_set", {{"channel", instrumentChannel}, {"instrument", "testSynth"}});
	CHECK(waitEditorEvent("plugin.editorClosed", instrumentChannel).at("slot") == instrumentChannel);
	CHECK_THAT(mcp.fails("plugin_openEditor", {{"slot", instrumentChannel}}), ContainsSubstring("hosted instrument"));
	CHECK_THAT(mcp.fails("plugin_openEditor", {{"slot", 999999}}), ContainsSubstring("999999"));
}

TEST_CASE("MCP clients take pictures of a hosted plugin's editor", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	useTestPluginHost(engine);
	McpClient mcp(engine);
	mcp.call("project_new");
	mcp.call("audio_setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}});
	REQUIRE(scanTestPlugin(mcp, dir.path() / "gain.test") == "test:gain");
	const Json track = mcp.call("track_add", {{"type", "audio"}});
	const int64_t slot =
		idOf(mcp.call("plugin_insert", {{"channel", idOf(track.at("channel"))}, {"plugin", "test:gain"}}).at("slot"));
	const auto done = [&mcp](const Json& started) { return mcp.waitJob(started.at("job").at("id").get<uint64_t>()); };
	const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
	while (mcp.call("plugin_get", {{"slot", slot}}).at("slot").at("status") != "active")
	{
		REQUIRE(std::chrono::steady_clock::now() < deadline);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}

	const Json arguments = {{"slot", slot}};
	const std::string path = (dir.path() / "editor.png").u8string();
	const Json saving = {{"slot", slot}, {"path", path}};
	CHECK(mcp.fails("plugin_editorScreenshot", arguments) == "the slot's editor isn't open");
	const Json refused = done(mcp.call("plugin_saveEditorScreenshot", saving));
	CHECK(refused.at("state") == "failed");
	CHECK(refused.at("error") == "the slot's editor isn't open");
	CHECK_FALSE(std::filesystem::exists(std::filesystem::u8path(path)));
	CHECK_THAT(mcp.fails("plugin_editorScreenshot", {{"slot", 999999}}), ContainsSubstring("999999"));

	// A floating editor is a window of the plugin's own.
	REQUIRE(done(mcp.call("plugin_openEditor", {{"slot", slot}, {"floating", true}})).at("state") == "done");
	CHECK_THAT(mcp.fails("plugin_editorScreenshot", arguments), ContainsSubstring("no frame window"));
	REQUIRE(done(mcp.call("plugin_closeEditor", arguments)).at("state") == "done");

#ifdef _WIN32
	// Taken right after it was asked to open: the picture waits for that.
	mcp.call("plugin_openEditor", arguments);
	const gnubase::ui::Image image = mcp.picture("plugin_editorScreenshot", arguments);
	CHECK(image.width == 640);
	CHECK(image.height == 480);
	CHECK(image.pixel(10, 10) == std::array<uint8_t, 4>{255, 128, 0, 255});
	CHECK(image.pixel(630, 470) == std::array<uint8_t, 4>{0, 64, 255, 255});
	const Json saved = done(mcp.call("plugin_saveEditorScreenshot", saving));
	REQUIRE(saved.at("state") == "done");
	CHECK(saved.at("result") == Json{{"slot", slot}, {"path", path}, {"width", 640}, {"height", 480}});
	const std::optional<gnubase::ui::Image> file = gnubase::ui::readPng(std::filesystem::u8path(path));
	REQUIRE(file.has_value());
	CHECK(file.value_or(gnubase::ui::Image()).pixels == image.pixels);
	const Json lost = done(mcp.call(
		"plugin_saveEditorScreenshot", {{"slot", slot}, {"path", (dir.path() / "missing" / "editor.png").u8string()}}));
	CHECK(lost.at("state") == "failed");
	CHECK_THAT(lost.at("error").get<std::string>(), ContainsSubstring("can't write"));
#endif
}

TEST_CASE(
	"MCP clients create a standalone rack instrument with a hosted instrument and play MIDI into it", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	useTestPluginHost(engine);
	McpClient mcp(engine);
	mcp.call("project_new");
	mcp.call(
		"audio_setDevice", {{"sampleRate", 48000.0}, {"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 2}});
	REQUIRE(scanTestPlugin(mcp, dir.path() / "synth.test") == "test:synth");

	// instrument.createRack makes a return playing the plugin and a MIDI track routed to it.
	const Json rack = mcp.call("instrument_createRack", {{"instrument", "test:synth"}, {"name", "Lead"}});
	CHECK(rack.at("track").at("type") == "rackInstrument");
	CHECK(rack.at("track").at("name") == "Lead");
	const int64_t rackChannel = idOf(rack.at("channel"));
	CHECK(rack.at("channel").at("instrument") == "test:synth");
	CHECK(rack.at("channel").at("instrumentActive") == true);
	CHECK(rack.at("folder").get<int64_t>() != 0);
	const int64_t midiTrack = rack.at("midiTrack").get<int64_t>();
	REQUIRE(midiTrack != 0);
	const Json routed = mcp.project();
	int64_t midiChannel = 0;
	for (const Json& track : routed.at("tracks"))
		if (track.at("id") == midiTrack)
			midiChannel = track.at("channel").get<int64_t>();
	REQUIRE(midiChannel != 0);
	CHECK(channelOf(routed, midiChannel).at("output") == rackChannel);
	const Json volume = waitInstrumentParameter(mcp, rackChannel, "Volume");
	REQUIRE(!volume.is_null());

	// A note on the MIDI track routed to the return plays through the hosted synth.
	const Json part =
		mcp.call("midiPart_add", {{"track", midiTrack}, {"position", 0}, {"length", g_quarter}}).at("part");
	mcp.call("note_add",
		{{"part", idOf(part)},
			{"notes", {{{"position", 0}, {"length", g_quarter / 2}, {"pitch", 69}, {"velocity", 1.0}}}}});
	mcp.call("transport_play");
	mcp.call("audio_render", {{"frames", 24000}});
	mcp.call("transport_stop");
	const Json playing = mcp.call("audio_analyze", {{"channels", {0}}, {"start", 0}, {"frames", 12000}, {"peaks", 1}});
	const std::vector<double> found = frequencies(playing.at("channels").at(0));
	REQUIRE(!found.empty());
	CHECK(std::abs(found[0] - 440.0) < 2.0);
	const Json captured = mcp.call("midi_capture").at("captured");
	const bool noteOn = std::any_of(captured.begin(), captured.end(),
		[rackChannel](const Json& event)
		{
			const Json& bytes = event.at("bytes");
			return event.at("channel") == rackChannel && bytes.size() >= 2 && bytes.at(0) == 0x90 && bytes.at(1) == 69;
		});
	CHECK(noteOn);

	// track.add makes another standalone return playing the same plugin.
	const Json second = mcp.call("track_add", {{"type", "rackInstrument"}, {"instrument", "test:synth"}});
	CHECK(second.at("track").at("type") == "rackInstrument");
	CHECK(second.at("channel").at("instrument") == "test:synth");
}

TEST_CASE("MCP clients compensate a hosted instrument's reported latency", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	useTestPluginHost(engine);
	McpClient mcp(engine);
	mcp.call("project_new");
	mcp.call(
		"audio_setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	REQUIRE(scanTestPlugin(mcp, dir.path() / "latencyinstrument.test") == "test:latencyinstrument");
	REQUIRE(scanTestPlugin(mcp, dir.path() / "plaininstrument.test") == "test:plaininstrument");

	// Two instrument tracks panned apart, both playing a steady tone: one reports 128 samples of latency, the other
	// none. Delay compensation delays the plain path so both tones start and end at the same frames.
	const auto addTone = [&mcp](const char* instrument, double pan)
	{
		const Json track = mcp.call("track_add", {{"type", "instrument"}});
		const int64_t channel = idOf(track.at("channel"));
		mcp.call("channel_set", {{"channel", channel}, {"instrument", instrument}, {"pan", pan}});
		REQUIRE(!waitInstrumentParameter(mcp, channel, "Latency").is_null());
		return channel;
	};
	const int64_t delayed = addTone("test:latencyinstrument", -1.0);
	const int64_t plain = addTone("test:plaininstrument", 1.0);
	for (const int64_t channel : {delayed, plain})
		mcp.call("midi_inject",
			{{"channel", channel},
				{"messages",
					{{{"position", 0}, {"bytes", {0x90, 60, 127}}}, {{"position", 3000}, {"bytes", {0x80, 60, 0}}}}}});
	mcp.call("transport_play");
	mcp.call("audio_render", {{"frames", 6000}});
	mcp.call("transport_stop");

	const auto range = [&mcp](int channel)
	{
		const std::vector<float> samples =
			mcp.call("audio_capture", {{"channel", channel}, {"start", 0}, {"frames", 6000}})
				.at("samples")
				.get<std::vector<float>>();
		std::pair<size_t, size_t> result{samples.size(), 0};
		for (size_t i = 0; i < samples.size(); ++i)
			if (std::abs(samples[i]) > 0.01f)
			{
				if (result.first == samples.size())
					result.first = i;
				result.second = i;
			}
		return result;
	};
	const std::pair<size_t, size_t> left = range(0);
	const std::pair<size_t, size_t> right = range(1);
	CHECK(left.first == 128);
	CHECK(right.first == 128);
	CHECK(left.second == 3127);
	CHECK(right.second == 3127);
}
#endif
