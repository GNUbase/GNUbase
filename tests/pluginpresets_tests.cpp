// SPDX-License-Identifier: GPL-3.0-or-later
// Plugin presets (#72): plugin.presets, plugin.savePreset, plugin.loadPreset and plugin.removePreset keep GNUbase
// user presets as the format's own state files in the settings folder, and loading one applies its state to the slot.
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	Json pluginTarget(ObjectId slot, uint32_t parameter)
	{
		return {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}};
	}
}

TEST_CASE("plugin presets are saved as state files in the settings folder and loaded back", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const Json slot = run(client, "plugin.insert", {{"channel", channel}, {"plugin", "builtin:eq"}}).at("slot");
	const ObjectId slotId = slot.at("id").get<ObjectId>();
	gnubase::test::waitForPlugin(client, slotId);

	run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}, {"value", -6.0}});
	run(client, "audio.render", {{"frames", 64}});
	const Json saved = run(client, "plugin.savePreset", {{"slot", slotId}, {"name", "Warm"}});
	const Json savedJob = gnubase::test::waitForJob(client, saved.at("job").at("id").get<uint64_t>());
	REQUIRE(savedJob.at("state") == "done");
	const std::string file = savedJob.at("result").at("file").get<std::string>();
	CHECK((std::filesystem::path(file).extension() == ".state"));
	CHECK(std::filesystem::is_regular_file(file));

	const Json listed = run(client, "plugin.presets", {{"slot", slotId}}).at("presets");
	const auto warm =
		std::find_if(listed.begin(), listed.end(), [](const Json& each) { return each.at("name") == "Warm"; });
	REQUIRE(warm != listed.end());
	CHECK(warm->at("source") == "user");
	CHECK(warm->at("user") == true);
	CHECK(warm->at("location") == file);

	run(client, "parameter.set", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}, {"value", 3.0}});
	run(client, "audio.render", {{"frames", 64}});
	const Json loaded = run(client, "plugin.loadPreset", {{"slot", slotId}, {"name", "Warm"}, {"source", "user"}});
	const Json loadedJob = gnubase::test::waitForJob(client, loaded.at("job").at("id").get<uint64_t>());
	REQUIRE(loadedJob.at("state") == "done");
	CHECK(loadedJob.at("result").at("slot").at("id") == slotId);
	CHECK(run(client, "parameter.get", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}})
			  .at("parameter")
			  .at("value") == -6.0);

	run(client, "history.undo");
	CHECK(run(client, "parameter.get", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}})
			  .at("parameter")
			  .at("value") == 3.0);
	run(client, "history.redo");
	CHECK(run(client, "parameter.get", {{"channel", channel}, {"target", pluginTarget(slotId, 0)}})
			  .at("parameter")
			  .at("value") == -6.0);

	const Result missing =
		client.call("plugin.loadPreset", {{"slot", slotId}, {"name", "Missing"}, {"source", "user"}});
	REQUIRE(missing.ok());
	const Json failedJob = gnubase::test::waitForJob(client, missing.value.at("job").at("id").get<uint64_t>());
	CHECK(failedJob.at("state") == "failed");
	CHECK_THAT(failedJob.at("error").get<std::string>(), ContainsSubstring("no plugin preset"));

	run(client, "plugin.removePreset", {{"slot", slotId}, {"name", "Warm"}});
	CHECK(!std::filesystem::exists(file));
	const Json after = run(client, "plugin.presets", {{"slot", slotId}}).at("presets");
	CHECK(std::none_of(after.begin(), after.end(), [](const Json& each) { return each.at("name") == "Warm"; }));

	const Result badName = client.call("plugin.savePreset", {{"slot", slotId}, {"name", "bad/name"}});
	CHECK(!badName.ok());
	const Result noPreset = client.call("plugin.removePreset", {{"slot", slotId}, {"name", "Warm"}});
	CHECK(!noPreset.ok());
}
