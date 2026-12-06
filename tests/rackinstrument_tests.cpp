// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << ": " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	Json addRack(Client& client)
	{
		return run(
			client, "track.add", {{"type", "rackInstrument"}, {"name", "Shared synth"}, {"instrument", "testSynth"}});
	}

	Json instrumentTarget()
	{
		return {{"type", "instrument"}, {"parameter", 0}};
	}

	void addNotes(Client& client, ObjectId output, int pitch)
	{
		const Json midi = run(client, "track.add", {{"type", "midi"}, {"output", output}});
		const Json part =
			run(client, "midiPart.add", {{"track", midi.at("track").at("id")}, {"position", 0}, {"length", 3440640}});
		run(client, "note.add",
			{{"part", part.at("part").at("id")},
				{"notes", {{{"position", 0}, {"length", 860160}, {"pitch", pitch}, {"velocity", 1.0}}}}});
	}

	std::vector<float> render(const std::string& type, bool automated, bool active = true, bool reactivate = false)
	{
		Engine engine;
		Client client(engine);
		run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
		const Json synth = run(client, "track.add", {{"type", type}, {"instrument", "testSynth"}});
		const auto channel = synth.at("channel").at("id").get<ObjectId>();
		if (!active)
			run(client, "instrument.setActive", {{"channel", channel}, {"active", false}});
		if (reactivate)
			run(client, "instrument.setActive", {{"channel", channel}, {"active", true}});
		addNotes(client, channel, 60);
		addNotes(client, channel, 67);
		if (automated)
		{
			const Json lane = run(
				client, "automationLane.add", {{"track", synth.at("track").at("id")}, {"target", instrumentTarget()}});
			run(client, "automationPoint.add",
				{{"lane", lane.at("lane").at("id")}, {"points", {{{"position", 0}, {"value", 0.0}}}}});
		}
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 6000}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 6000}})
			.at("samples")
			.get<std::vector<float>>();
	}
}

TEST_CASE("standalone rack instruments own a return channel without a MIDI part or input", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json rack = addRack(client);
	const Json track = rack.at("track").at("id");
	const Json channel = rack.at("channel").at("id");
	CHECK(rack.at("track").at("type") == "rackInstrument");
	CHECK(rack.at("channel").at("instrument") == "testSynth");
	CHECK(rack.at("channel").at("track") == track);
	const Json project = run(client, "project.get");
	CHECK(project.at("tracks").size() == 1);
	CHECK(project.at("midiParts").empty());
	const auto refused = [&](const std::string& command, const Json& parameters)
	{
		const Result result = client.call(command, parameters);
		INFO(command << ": " << result.error);
		CHECK(!result.ok());
		CHECK(run(client, "project.get") == project);
	};
	refused("midiPart.add", {{"track", track}, {"position", 0}, {"length", 3440640}});
	refused("channel.set", {{"channel", channel}, {"recordEnable", true}});
	refused("channel.set", {{"channel", channel}, {"monitor", true}});
	refused("channel.set", {{"channel", channel}, {"instrument", "gainPan"}});
	refused("channel.set", {{"channel", channel}, {"input", project.at("busses")[0].at("id")}});
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("tracks").empty());
	run(client, "history.redo");
	CHECK(run(client, "project.get") == project);
}

TEST_CASE("rack instrument creation organises folders and a MIDI source as one persistent undo step", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json before = run(client, "project.get");
	const Json added = run(client, "instrument.createRack", {{"instrument", "testSynth"}, {"name", "Lead <one>"}});
	const Json project = run(client, "project.get");
	REQUIRE(project.at("tracks").size() == 4);
	CHECK(project.at("tracks")[0].at("name") == "Rack Instruments");
	CHECK(project.at("tracks")[1].at("name") == "Lead <one>");
	CHECK(project.at("tracks")[1].at("parent") == project.at("tracks")[0].at("id"));
	CHECK(added.at("track").at("parent") == project.at("tracks")[1].at("id"));
	CHECK(added.at("track").at("type") == "rackInstrument");
	CHECK(project.at("tracks")[3].at("id") == added.at("midiTrack"));
	CHECK(project.at("tracks")[3].at("parent") == 0);
	CHECK(project.at("channels")[1].at("output") == added.at("channel").at("id"));
	run(client, "history.undo");
	CHECK(run(client, "project.get") == before);
	run(client, "history.redo");
	CHECK(run(client, "project.get") == project);
	const Json second = run(client, "instrument.createRack", {{"instrument", "testSynth"}, {"midiTrack", false}});
	CHECK(second.at("midiTrack") == 0);
	CHECK(second.at("track").at("name") == "Test synth");
	CHECK(second.at("track").at("parent") != added.at("track").at("parent"));
	const Json saved = run(client, "project.get");
	CHECK(saved.at("tracks").size() == 6); // reuse the root, add an instance folder and return
	for (const Json& bad : {Json{{"instrument", "gainPan"}}, Json{{"instrument", ""}},
			 Json{{"instrument", "testSynth"}, {"output", 999999}}})
	{
		CHECK(!client.call("instrument.createRack", bad).ok());
		CHECK(run(client, "project.get") == saved);
	}
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "organised-rack.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get") == saved);
}

TEST_CASE("standalone rack instruments accept several MIDI tracks and removal disconnects them undoably", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json rack = addRack(client);
	const auto channel = rack.at("channel").at("id").get<ObjectId>();
	addNotes(client, channel, 60);
	addNotes(client, channel, 67);
	const Json sent = run(client, "track.add", {{"type", "midi"}});
	run(client, "channel.set",
		{{"channel", sent.at("channel").at("id")},
			{"midiSends", {{"slots", {{{"effect", "transformer"}, {"output", channel}}}}}}});
	run(client, "instrument.loadProgram", {{"channel", channel}, {"program", "Pad"}});
	run(client, "parameter.set", {{"channel", channel}, {"target", instrumentTarget()}, {"value", 0.4}});
	const Json before = run(client, "project.get");
	run(client, "track.remove", {{"track", rack.at("track").at("id")}});
	const Json removed = run(client, "project.get");
	REQUIRE(removed.at("channels").size() == 3);
	for (const Json& midi : removed.at("channels"))
	{
		CHECK(midi.at("output") == 0);
		for (const Json& send : midi.at("midiSends").at("slots"))
			CHECK(send.at("output") == 0);
	}
	run(client, "history.undo");
	CHECK(run(client, "project.get") == before);
	run(client, "history.redo");
	CHECK(run(client, "project.get") == removed);
}

TEST_CASE(
	"standalone rack instruments preserve their type routing parameters and automation in project files", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json rack = addRack(client);
	const auto channel = rack.at("channel").at("id").get<ObjectId>();
	addNotes(client, channel, 60);
	addNotes(client, channel, 67);
	run(client, "parameter.set", {{"channel", channel}, {"target", instrumentTarget()}, {"value", 0.4}});
	const Json lane =
		run(client, "automationLane.add", {{"track", rack.at("track").at("id")}, {"target", instrumentTarget()}});
	run(client, "automationPoint.add",
		{{"lane", lane.at("lane").at("id")}, {"points", {{{"position", 0}, {"value", 0.75}}}}});
	const Json saved = run(client, "project.get");
	const Json restored = toJson(projectFromJson(saved));
	// project.get also includes derived MIDI-part properties, which aren't part of the stored document.
	for (const char* key : {"tracks", "channels", "automation"})
	{
		INFO(key);
		CHECK(restored.at(key) == saved.at(key));
	}
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "rack.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get") == saved);
	// An unloaded return remains a rack instrument and can have another instrument loaded later.
	run(client, "channel.set", {{"channel", channel}, {"instrument", ""}});
	const Project unloaded = projectFromJson(run(client, "project.get"));
	CHECK(unloaded.channels.at(channel).instrument.empty());
	CHECK(unloaded.channels.at(channel).instrumentParameters.empty());
	run(client, "channel.set", {{"channel", channel}, {"instrument", "testSynth"}});
	CHECK(run(client, "parameter.get", {{"channel", channel}, {"target", instrumentTarget()}})
			  .at("parameter")
			  .at("value") == 0.25);
}

TEST_CASE("standalone rack instruments play routed MIDI and instrument automation through the existing audio path",
	"[integration]")
{
	const std::vector<float> rack = render("rackInstrument", false);
	CHECK(std::any_of(rack.begin(), rack.end(), [](float sample) { return std::abs(sample) > 0.01F; }));
	CHECK(rack == render("instrument", false));
	const std::vector<float> automated = render("rackInstrument", true);
	CHECK(std::all_of(automated.begin(), automated.end(), [](float sample) { return sample == 0.0F; }));
}

TEST_CASE("instrument activation and A/B banks are undoable and persistent", "[unit]")
{
	for (const char* type : {"instrument", "rackInstrument"})
	{
		INFO(type);
		Engine engine;
		Client client(engine);
		const Json synth = run(client, "track.add", {{"type", type}, {"instrument", "testSynth"}});
		const Json channel = synth.at("channel").at("id");
		const auto level = [&]
		{
			return run(client, "parameter.get", {{"channel", channel}, {"target", instrumentTarget()}})
				.at("parameter")
				.at("value");
		};
		run(client, "parameter.set", {{"channel", channel}, {"target", instrumentTarget()}, {"value", 0.4}});
		run(client, "instrument.switchSettings", {{"channel", channel}});
		CHECK(level() == 0.4); // B starts as a copy of A
		run(client, "parameter.set", {{"channel", channel}, {"target", instrumentTarget()}, {"value", 0.7}});
		run(client, "instrument.switchSettings", {{"channel", channel}});
		CHECK(level() == 0.4);
		run(client, "instrument.copySettingsToOther", {{"channel", channel}});
		const Json copied = run(client, "project.get");
		run(client, "history.undo");
		CHECK(run(client, "project.get") != copied);
		run(client, "history.redo");
		CHECK(run(client, "project.get") == copied);
		run(client, "instrument.switchSettings", {{"channel", channel}});
		CHECK(level() == 0.4); // Copy A to B did not switch banks
		run(client, "parameter.set", {{"channel", channel}, {"target", instrumentTarget()}, {"value", 0.6}});
		const Json before = run(client, "project.get");
		run(client, "instrument.setActive", {{"channel", channel}, {"active", false}});
		const Json saved = run(client, "project.get");
		CHECK(saved.at("channels")[0].at("instrument") == "testSynth");
		CHECK(!saved.at("channels")[0].at("instrumentActive").get<bool>());
		CHECK(saved.at("channels")[0].at("settingsB") == true);
		run(client, "history.undo");
		CHECK(run(client, "project.get") == before);
		run(client, "history.redo");
		CHECK(run(client, "project.get") == saved);
		CHECK(toJson(projectFromJson(saved)).at("channels") == saved.at("channels"));
		Json older = saved;
		older["channels"][0].erase("instrumentActive");
		CHECK(toJson(projectFromJson(older)).at("channels")[0].at("instrumentActive") == true);
		const gnubase::test::TempDir dir;
		const std::string file = (dir.path() / "instrument-banks.dawproject").u8string();
		run(client, "project.save", {{"path", file}});
		run(client, "project.new");
		run(client, "project.load", {{"path", file}});
		CHECK(run(client, "project.get") == saved);
		run(client, "instrument.switchSettings", {{"channel", channel}});
		CHECK(level() == 0.4);
		run(client, "history.undo");
		CHECK(level() == 0.6);
		const Json audio = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id");
		CHECK(!client.call("instrument.setActive", {{"channel", audio}, {"active", false}}).ok());
		CHECK(!client.call("instrument.switchSettings", {{"channel", audio}}).ok());
		CHECK(!client.call("instrument.copySettingsToOther", {{"channel", audio}}).ok());
	}
}

TEST_CASE("inactive rack instruments stop their source and reactivate with their settings", "[integration]")
{
	const std::vector<float> active = render("rackInstrument", false);
	const std::vector<float> inactive = render("rackInstrument", false, false);
	CHECK(std::all_of(inactive.begin(), inactive.end(), [](float value) { return value == 0.0F; }));
	CHECK(active == render("rackInstrument", false, false, true));
}

TEST_CASE("loading a different instrument activates it while same-instrument edits keep it inactive", "[unit]")
{
	for (const char* type : {"instrument", "rackInstrument"})
	{
		Engine engine;
		Client client(engine);
		const Json synth = run(client, "track.add", {{"type", type}, {"instrument", "testSynth"}});
		const Json channel = synth.at("channel").at("id");
		run(client, "instrument.switchSettings", {{"channel", channel}});
		run(client, "instrument.setActive", {{"channel", channel}, {"active", false}});
		const Json inactive = run(client, "project.get");
		const auto active = [&]
		{ return run(client, "project.get").at("channels")[0].at("instrumentActive").get<bool>(); };
		run(client, "channel.set", {{"channel", channel}, {"instrument", "testSynth"}});
		CHECK(run(client, "project.get") == inactive);
		run(client, "instrument.loadProgram", {{"channel", channel}, {"program", "Pad"}});
		CHECK(!active());
		run(client, "history.undo");
		CHECK(run(client, "project.get") == inactive);
		CHECK(!client.call("channel.set", {{"channel", channel}, {"instrument", "missingInstrument"}}).ok());
		CHECK(run(client, "project.get") == inactive);
		run(client, "channel.set", {{"channel", channel}, {"instrument", "noteProbe"}});
		const Json replacement = run(client, "project.get");
		CHECK(active());
		CHECK(replacement.at("channels")[0].at("settingsB") == false);
		CHECK(replacement.at("channels")[0].at("otherParameters").is_null());
		run(client, "history.undo");
		CHECK(run(client, "project.get") == inactive);
		run(client, "history.redo");
		CHECK(run(client, "project.get") == replacement);
		run(client, "instrument.setActive", {{"channel", channel}, {"active", false}});
		run(client, "channel.set", {{"channel", channel}, {"instrument", ""}});
		CHECK(!active());
		run(client, "channel.set", {{"channel", channel}, {"instrument", "testSynth"}});
		CHECK(active());
	}
}
