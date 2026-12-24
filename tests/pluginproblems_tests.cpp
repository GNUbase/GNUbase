// SPDX-License-Identifier: GPL-3.0-or-later
// Plugins of a project that this computer can't load (#2933, docs/features/plugin-slots.md): plugin.problems lists them
// with why, plugin.problemsChanged says when to ask, and saving the project keeps them as they were.
#include "engine/dawproject/dawproject.h"
#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/plugins/pluginmanager.h"
#include "platform/audio/device.h"
#include "platform/midi/port.h"
#include "testutils/missingplugins.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

using namespace gnubase;
using namespace gnubase::engine;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	void openDevice(Client& client)
	{
		run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	}

	// What plugin.problems lists once the engine has tried every plugin.
	Json settledProblems(Client& client)
	{
		for (;;)
		{
			Json problems = run(client, "plugin.problems");
			if (problems.at("settled") == true)
				return problems.at("plugins");
			// Asking says that a change is waited for, so none is missed.
			REQUIRE(test::waitForEvent(client, "plugin.problemsChanged"));
		}
	}

	Project load(const std::filesystem::path& file)
	{
		const test::TempDir media;
		return loadDawProject(file.u8string(), media.path().u8string());
	}
}

TEST_CASE("plugins that aren't installed are listed once a project is open, and saving keeps them", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	const test::MissingPlugins missing = test::saveWithMissingPlugins(file);

	Engine engine;
	Client client(engine);
	// A project without such plugins has nothing to wait for, also without a device.
	CHECK(run(client, "plugin.problems") == Json{{"settled", true}, {"plugins", Json::array()}});

	// Plugins load for a device: nothing is known before one is open.
	run(client, "project.load", {{"path", file.u8string()}});
	CHECK(run(client, "plugin.problems") == Json{{"settled", false}, {"plugins", Json::array()}});
	openDevice(client);
	const Json effect = {{"slot", missing.slot}, {"channel", missing.effectChannel}, {"track", missing.effectTrack},
		{"trackName", "Vocals"}, {"plugin", missing.effect}, {"name", "Lost Reverb"}, {"instrument", false},
		{"status", "failed"}, {"reason", "missing"}, {"error", ""}};
	const Json instrument = {{"slot", missing.instrumentChannel}, {"channel", missing.instrumentChannel},
		{"track", missing.instrumentTrack}, {"trackName", "Keys"}, {"plugin", missing.instrument},
		{"name", "Lost Synth"}, {"instrument", true}, {"status", "failed"}, {"reason", "missing"}, {"error", ""}};
	const Json listed = settledProblems(client);
	REQUIRE(listed.size() == 2);
	CHECK(listed.at(0) == effect);
	CHECK(listed.at(1) == instrument);

	// A scan that finds neither ends with the same list.
	run(client, "plugins.scan", {{"paths", Json::array({(dir.path() / "none.clap").u8string()})}});
	REQUIRE(test::waitForEvent(client, "plugins.scanned"));
	CHECK(settledProblems(client) == listed);

	// Saved here, the project loses nothing.
	const std::filesystem::path again = dir.path() / "again.dawproject";
	run(client, "project.save", {{"path", again.u8string()}});
	const Project before = load(file);
	const Project after = load(again);
	CHECK(after.slots.at(missing.slot) == before.slots.at(missing.slot));
	CHECK(after.slots.at(missing.slot).state != nullptr);
	CHECK(after.channels.at(missing.instrumentChannel) == before.channels.at(missing.instrumentChannel));
	CHECK(after.channels.at(missing.instrumentChannel).instrumentState != nullptr);
	REQUIRE(after.automation.size() == 1);
	CHECK(toJson(after.automation.begin()->second) == toJson(before.automation.at(after.automation.begin()->first)));
	CHECK(after.instrumentNames.at(missing.instrument) == "Lost Synth");

	// The slot goes, and with it its entry; a project without missing plugins has none.
	run(client, "plugin.remove", {{"slot", missing.slot}});
	CHECK(settledProblems(client) == Json::array({instrument}));
	run(client, "project.new");
	CHECK(settledProblems(client).empty());
}

TEST_CASE("plugin.problems says why a plugin wasn't loaded", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "song.dawproject";
	const test::MissingPlugins missing = test::saveWithMissingPlugins(file);

	SECTION("it fails to start")
	{
		Engine engine;
		engine.setRenderPluginFactory([](const std::string&, uint32_t, plugin::Host&) -> std::unique_ptr<plugin::Plugin>
			{ throw std::runtime_error("no license"); });
		Client client(engine);
		run(client, "project.load", {{"path", file.u8string()}});
		openDevice(client);
		for (const Json& each : settledProblems(client))
		{
			CHECK(each.at("reason") == "failed");
			CHECK(each.at("error") == "no license");
		}
	}
	SECTION("the engine runs without third-party plugins")
	{
		Engine engine(audio::makeBackends(), {}, gnubase::midi::makeBackends(), {}, true);
		Client client(engine);
		run(client, "project.load", {{"path", file.u8string()}});
		openDevice(client);
		const Json listed = settledProblems(client);
		REQUIRE(listed.size() == 2);
		CHECK(listed.at(0).at("reason") == "safeMode");
		CHECK(listed.at(1).at("reason") == "safeMode");
	}
	SECTION("its external effect isn't set up")
	{
		Project project = load(file);
		project.slots.at(missing.slot).plugin = "external:Plate";
		REQUIRE(saveDawProject(project, file.u8string(), {}).empty());
		Engine engine;
		Client client(engine);
		run(client, "project.load", {{"path", file.u8string()}});
		openDevice(client);
		const Json listed = settledProblems(client);
		REQUIRE(listed.size() == 2);
		CHECK(listed.at(0).at("reason") == "externalEffect");
		CHECK(listed.at(0).at("status") == "unavailable");
		CHECK(listed.at(1).at("reason") == "missing");
	}
}
