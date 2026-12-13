// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/document.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <filesystem>
#include <mutex>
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

TEST_CASE("instrument sound presets are renamed and removed in the user's library", "[unit]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Added synth = add(client, {{"type", "instrument"}, {"instrument", "testSynth"}});
	run(client, "instrument.savePreset", {{"channel", synth.channel}, {"name", "First"}});
	run(client, "instrument.savePreset", {{"channel", synth.channel}, {"name", "Second"}});
	const Json before = run(client, "project.get");
	const Json position = run(client, "history.get").at("position");
	std::mutex mutex;
	std::vector<std::string> announced;
	const Listener listener(engine,
		[&](const Event& event)
		{
			if (event.name != "instrument.presetsChanged")
				return;
			const std::scoped_lock lock(mutex);
			announced.push_back(event.data.at("name").get<std::string>());
		});
	run(client, "instrument.renamePreset", {{"name", "First"}, {"newName", "Renamed & bright"}});
	const auto names = [&]
	{
		std::vector<std::string> result;
		const Json listed = run(client, "instrument.presets");
		for (const Json& preset : listed.at("presets"))
			result.push_back(preset.at("name").get<std::string>());
		return result;
	};
	CHECK(names() == std::vector<std::string>{"Renamed & bright", "Second"});
	CHECK_THAT(reject(client, "instrument.renamePreset", {{"name", "Second"}, {"newName", "Renamed & bright"}}),
		ContainsSubstring("already"));
	CHECK_THAT(reject(client, "instrument.renamePreset", {{"name", "Absent"}, {"newName", "Other"}}),
		ContainsSubstring("no instrument preset"));
	CHECK_THAT(reject(client, "instrument.renamePreset", {{"name", "Second"}, {"newName", "../bad"}}),
		ContainsSubstring("name"));
	run(client, "instrument.removePreset", {{"name", "Second"}});
	CHECK(names() == std::vector<std::string>{"Renamed & bright"});
	CHECK_THAT(
		reject(client, "instrument.removePreset", {{"name", "Second"}}), ContainsSubstring("no instrument preset"));
	CHECK(run(client, "project.get") == before);
	CHECK(run(client, "history.get").at("position") == position);
	const std::scoped_lock lock(mutex);
	CHECK(announced == std::vector<std::string>{"Renamed & bright", "Second"});
}

TEST_CASE("instrument sound presets keep the attributes they were saved with", "[unit]")
{
	const test::TempDir dir;
	const auto attributesOf = [](Client& client, const std::string& name)
	{
		Json found;
		const Json listed = run(client, "instrument.presets");
		for (const Json& preset : listed.at("presets"))
			if (preset.at("name") == name)
				found = preset.at("attributes");
		return found;
	};
	const Json attributes = {
		{"category", "Synth Lead"}, {"style", "Electronic"}, {"author", "Me & <you>"}, {"comment", "Bright"}};
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const Added synth = add(client, {{"type", "instrument"}, {"instrument", "testSynth"}});
		const Json position = run(client, "history.get").at("position");
		run(client, "instrument.savePreset",
			{{"channel", synth.channel}, {"name", "Tagged"}, {"attributes", attributes}});
		run(client, "instrument.savePreset", {{"channel", synth.channel}, {"name", "Plain"}});
		CHECK(attributesOf(client, "Tagged") == attributes);
		CHECK(attributesOf(client, "Plain") == Json::object());
		CHECK(run(client, "history.get").at("position") == position);
		// Empty values are left out; an attribute the presets don't have, or a value that isn't text, is refused.
		run(client, "instrument.savePreset",
			{{"channel", synth.channel}, {"name", "Plain"}, {"attributes", {{"category", "Pad"}, {"style", ""}}}});
		CHECK(attributesOf(client, "Plain") == Json{{"category", "Pad"}});
		reject(client, "instrument.savePreset",
			{{"channel", synth.channel}, {"name", "Plain"}, {"attributes", {{"colour", "Red"}}}});
		reject(client, "instrument.savePreset",
			{{"channel", synth.channel}, {"name", "Plain"}, {"attributes", {{"rating", 3}}}});
		CHECK(attributesOf(client, "Plain") == Json{{"category", "Pad"}});
		// Saving again replaces them, renaming keeps them, removing drops them.
		run(client, "instrument.savePreset", {{"channel", synth.channel}, {"name", "Plain"}});
		CHECK(attributesOf(client, "Plain") == Json::object());
		run(client, "instrument.renamePreset", {{"name", "Tagged"}, {"newName", "Lead"}});
		CHECK(attributesOf(client, "Lead") == attributes);
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	CHECK(attributesOf(client, "Lead") == attributes);
	run(client, "instrument.removePreset", {{"name", "Lead"}});
	const Added synth = add(client, {{"type", "instrument"}, {"instrument", "testSynth"}});
	run(client, "instrument.savePreset", {{"channel", synth.channel}, {"name", "Lead"}});
	CHECK(attributesOf(client, "Lead") == Json::object());
}

TEST_CASE("a default instrument sound preset is loaded with each new instance of its instrument", "[unit]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json target = {{"type", "instrument"}, {"parameter", 0}};
	const Added source = add(client, {{"type", "instrument"}, {"instrument", "testSynth"}});
	run(client, "parameter.set", {{"channel", source.channel}, {"target", target}, {"value", 0.3}});
	run(client, "instrument.savePreset", {{"channel", source.channel}, {"name", "Start"}});
	CHECK_THAT(reject(client, "instrument.setDefaultPreset", {{"instrument", "sampler"}, {"name", "Start"}}),
		ContainsSubstring("another instrument"));
	CHECK_THAT(reject(client, "instrument.setDefaultPreset", {{"instrument", "testSynth"}, {"name", "Absent"}}),
		ContainsSubstring("no instrument preset"));
	run(client, "instrument.setDefaultPreset", {{"instrument", "testSynth"}, {"name", "Start"}});
	const Json listed = run(client, "instrument.presets");
	REQUIRE(listed.at("presets").size() == 1);
	CHECK(listed.at("presets").at(0).at("default") == true);
	const auto value = [&](ObjectId channel)
	{ return run(client, "parameter.get", {{"channel", channel}, {"target", target}}).at("parameter").at("value"); };

	SECTION("new tracks, rack instruments and replaced instruments start with it, in their own undo step")
	{
		const int position = run(client, "history.get").at("position").get<int>();
		const Added track = add(client, {{"type", "instrument"}, {"instrument", "testSynth"}});
		CHECK(value(track.channel) == 0.3);
		CHECK(run(client, "history.get").at("position").get<int>() == position + 1);
		const Json rack = run(client, "instrument.createRack", {{"instrument", "testSynth"}, {"midiTrack", false}});
		CHECK(value(rack.at("channel").at("id").get<ObjectId>()) == 0.3);
		const Added other = add(client, {{"type", "rackInstrument"}, {"instrument", "sampler"}});
		run(client, "channel.set", {{"channel", other.channel}, {"instrument", "testSynth"}});
		CHECK(value(other.channel) == 0.3);
		run(client, "parameter.set", {{"channel", other.channel}, {"target", target}, {"value", 0.6}});
		const int edited = run(client, "history.get").at("position").get<int>();
		run(client, "channel.set", {{"channel", other.channel}, {"instrument", "testSynth"}});
		CHECK(value(other.channel) == 0.6); // reselecting the loaded instrument keeps its sound
		while (run(client, "history.get").at("position").get<int>() >= edited)
			run(client, "history.undo");
		CHECK(value(other.channel) == 0.3);
		run(client, "history.undo");
		CHECK(channelJson(client, other.channel).at("instrument") == "sampler");
		run(client, "history.redo");
		CHECK(value(other.channel) == 0.3);
	}
	SECTION("renaming keeps it the default, and removing or clearing it leaves new instances at their defaults")
	{
		run(client, "instrument.renamePreset", {{"name", "Start"}, {"newName", "Begin"}});
		CHECK(run(client, "instrument.presets").at("presets").at(0).at("default") == true);
		CHECK(value(add(client, {{"type", "instrument"}, {"instrument", "testSynth"}}).channel) == 0.3);
		const bool remove = GENERATE(true, false);
		if (remove)
			run(client, "instrument.removePreset", {{"name", "Begin"}});
		else
			run(client, "instrument.setDefaultPreset", {{"instrument", "testSynth"}, {"name", ""}});
		const Json presets = run(client, "instrument.presets").at("presets");
		CHECK((remove ? presets.empty() : presets.at(0).at("default") == false));
		CHECK(value(add(client, {{"type", "instrument"}, {"instrument", "testSynth"}}).channel) != 0.3);
	}
	SECTION("a default preset whose file went missing leaves the instrument at its defaults")
	{
		fs::remove(fs::u8path(listed.at("presets").at(0).at("file").get<std::string>()));
		CHECK(value(add(client, {{"type", "instrument"}, {"instrument", "testSynth"}}).channel) != 0.3);
	}
}

TEST_CASE(
	"default instrument presets load in transactions and results but not in sampler and drum track creation", "[unit]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json target = {{"type", "instrument"}, {"parameter", 0}};
	const Added synth = add(client, {{"type", "instrument"}, {"instrument", "testSynth"}});
	run(client, "parameter.set", {{"channel", synth.channel}, {"target", target}, {"value", 0.3}});
	run(client, "instrument.savePreset", {{"channel", synth.channel}, {"name", "Synth start"}});
	run(client, "instrument.setDefaultPreset", {{"instrument", "testSynth"}, {"name", "Synth start"}});
	const Json added = run(client, "track.add", {{"type", "instrument"}, {"instrument", "testSynth"}});
	CHECK(added.at("channel").at("instrumentParameters").at(0).at("value") == 0.3);
	const Json done = run(client, "history.transaction",
		{{"description", "Add"},
			{"commands",
				Json::array({{{"command", "track.add"},
					{"parameters", {{"type", "instrument"}, {"instrument", "testSynth"}}}}})}});
	const auto channel = done.at("results").at(0).at("channel").at("id").get<ObjectId>();
	CHECK(run(client, "parameter.get", {{"channel", channel}, {"target", target}}).at("parameter").at("value") == 0.3);

	const fs::path wav = dir.path() / "sound.wav";
	test::writeWav(wav, {std::vector<float>(4800, 0.25f), 1, 48000});
	const Json media = run(client, "media.add", {{"path", wav.u8string()}}).at("media").at("id");
	const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
	const bool sampler = GENERATE(true, false);
	const std::string command = sampler ? "sampler.create" : "drum.create";
	const Json plain = sampler ? Json{{"name", "Plain"}} : Json{{"kit", false}};
	const auto sound = [&](const Json& created)
	{
		Json result = channelJson(client, created.at("channel").at("id").get<ObjectId>());
		return Json{{"instrumentParameters", result.at("instrumentParameters")}, {"sample", result.at("sample")},
			{"pads", result.at("pads")}};
	};
	const Json before = sound(run(client, command, plain));
	Json source;
	if (sampler)
	{
		source = run(client, "sampler.create", {{"clip", clip}});
	}
	else
	{
		source = run(client, "drum.create", {{"kit", false}});
		run(client, "drum.loadPad", {{"track", source.at("track").at("id")}, {"pad", 36}, {"clip", clip}});
	}
	run(client, "instrument.savePreset", {{"channel", source.at("channel").at("id")}, {"name", "Sampled"}});
	run(client, "instrument.setDefaultPreset",
		{{"instrument", sampler ? "sampler" : "drumMachine"}, {"name", "Sampled"}});
	const auto clips = run(client, "project.get").at("clips").size();
	CHECK(sound(run(client, command, plain)) == before);
	CHECK(run(client, "project.get").at("clips").size() == clips);
}
