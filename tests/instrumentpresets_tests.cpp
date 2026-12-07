// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/document.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
namespace test = gnubase::test;
namespace fs = std::filesystem;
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

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		REQUIRE(!result.ok());
		return result.error;
	}

	struct Added
	{
		ObjectId track = 0;
		ObjectId channel = 0;
	};

	Added add(Client& client, Json parameters)
	{
		const Json added = run(client, "track.add", std::move(parameters));
		return {added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>()};
	}

	Json channelJson(Client& client, ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == id)
				return channel;
		FAIL("no channel " << id);
	}
}

TEST_CASE("instrument sound presets preserve only the sound across tracks returns and restarts", "[unit]")
{
	const test::TempDir dir;
	const char* type = GENERATE("instrument", "rackInstrument");
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const Added source = add(client, {{"type", type}, {"instrument", "testSynth"}});
		run(client, "parameter.set",
			{{"channel", source.channel}, {"target", {{"type", "instrument"}, {"parameter", 0}}}, {"value", 0.3}});
		const Json before = run(client, "project.get");
		const Json position = run(client, "history.get").at("position");
		const Json saved = run(client, "instrument.savePreset", {{"channel", source.channel}, {"name", "My sound"}});
		CHECK(fs::is_regular_file(fs::u8path(saved.at("file").get<std::string>())));
		CHECK(saved.at("missing").empty());
		CHECK(run(client, "project.get") == before);
		CHECK(run(client, "history.get").at("position") == position);
		CHECK(run(client, "instrument.presets").at("presets").size() == 1);
		CHECK_THAT(reject(client, "instrument.savePreset", {{"channel", source.channel}, {"name", "../bad"}}),
			ContainsSubstring("name"));
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Added target = add(client,
		{{"type", std::string(type) == "instrument" ? "rackInstrument" : "instrument"}, {"instrument", "testSynth"},
			{"name", "Keep me"}});
	run(client, "instrument.switchSettings", {{"channel", target.channel}});
	run(client, "instrument.setActive", {{"channel", target.channel}, {"active", false}});
	run(client, "channel.set", {{"channel", target.channel}, {"volume", -12}, {"pan", 0.25}});
	const Json before = channelJson(client, target.channel);
	const Json position = run(client, "history.get").at("position");
	run(client, "instrument.loadPreset", {{"channel", target.channel}, {"name", "My sound"}});
	const Json loaded = channelJson(client, target.channel);
	CHECK(loaded.at("instrumentParameters").at(0).at("value") == 0.3);
	for (const char* key : {"volume", "pan", "output", "instrumentActive", "settingsB", "otherParameters", "slots"})
		CHECK(loaded.at(key) == before.at(key));
	CHECK(run(client, "history.get").at("position").get<int>() == position.get<int>() + 1);
	run(client, "history.undo");
	CHECK(channelJson(client, target.channel) == before);
	run(client, "history.redo");
	CHECK(channelJson(client, target.channel) == loaded);
	const Added wrong = add(client, {{"type", "instrument"}, {"instrument", "sampler"}});
	const Json unchanged = run(client, "project.get");
	CHECK_THAT(reject(client, "instrument.loadPreset", {{"channel", wrong.channel}, {"name", "My sound"}}),
		ContainsSubstring("instrument"));
	CHECK(run(client, "project.get") == unchanged);
	CHECK_THAT(reject(client, "instrument.loadPreset", {{"channel", target.channel}, {"name", "Absent"}}),
		ContainsSubstring("preset"));
}

TEST_CASE("instrument sound presets embed sampler and drum sounds independently of their source project", "[unit]")
{
	const test::TempDir dir;
	const char* instrument = GENERATE("sampler", "drumMachine");
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const fs::path wav = dir.path() / "sound.wav";
	test::writeWav(wav, {std::vector<float>(4800, 0.25f), 1, 48000});
	const Json media = run(client, "media.add", {{"path", wav.u8string()}}).at("media").at("id");
	const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
	Json source;
	if (std::string(instrument) == "sampler")
	{
		source = run(client, "sampler.create", {{"clip", clip}});
	}
	else
	{
		source = run(client, "drum.create", {{"kit", false}});
		run(client, "drum.loadPad", {{"track", source.at("track").at("id")}, {"pad", 36}, {"clip", clip}});
	}
	run(client, "instrument.savePreset", {{"channel", source.at("channel").at("id")}, {"name", "Sampled"}});
	run(client, "project.new");
	fs::remove(wav);
	const Added target = add(client, {{"type", "rackInstrument"}, {"instrument", instrument}});
	run(client, "instrument.loadPreset", {{"channel", target.channel}, {"name", "Sampled"}});
	const Json project = run(client, "project.get");
	REQUIRE(project.at("media").size() == 1);
	CHECK(test::readWav(fs::u8path(project.at("media").at(0).at("path").get<std::string>())).samples ==
		std::vector<float>(4800, 0.25f));
	const Json sound = channelJson(client, target.channel);
	CHECK((std::string(instrument) == "sampler" ? sound.at("sample") : sound.at("pads").at(0).at("sample")) != 0);
	run(client, "instrument.loadPreset", {{"channel", target.channel}, {"name", "Sampled"}});
	CHECK(run(client, "project.get").at("clips").size() == 1);
	CHECK(run(client, "project.get").at("media").size() == 1);
}
