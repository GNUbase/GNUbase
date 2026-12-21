// SPDX-License-Identifier: GPL-3.0-or-later
// Layered instruments (#1854, docs/features/layered-instruments.md): several instrument tracks played from the parts of
// one MIDI track, each through a filter of its own.
#include "engine/dawproject/dawproject.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	constexpr int64_t g_beat = 24000;        // samples at 120 BPM and 48 kHz
	constexpr int64_t g_beatTicks = 1720320; // ticks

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
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	// A layered instrument of three note probes, with a part on its source: a note on each beat, with these pitches,
	// velocities (0 to 1) and MIDI channels (0 to 15).
	struct Stack
	{
		struct Note
		{
			int pitch = 60;
			double velocity = 0.5;
			int channel = 0;
		};

		explicit Stack(const std::vector<Note>& notes, size_t layerCount = 3)
		{
			run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
			folder = run(client, "layered.create", {{"name", "Stack"}}).at("folder").at("id").get<ObjectId>();
			source = run(client, "layered.list").at("layered").at(0).at("source").get<ObjectId>();
			for (size_t i = 0; i < layerCount; ++i)
				layers.push_back(addLayer());
			part = run(client, "midiPart.add", {{"track", source}, {"position", 0}, {"length", 8 * g_beatTicks}})
					   .at("part")
					   .at("id")
					   .get<ObjectId>();
			Json list = Json::array();
			for (size_t i = 0; i < notes.size(); ++i)
				list.push_back({{"position", static_cast<int64_t>(i) * g_beatTicks}, {"length", g_beatTicks / 2},
					{"pitch", notes[i].pitch}, {"velocity", notes[i].velocity}, {"channel", notes[i].channel}});
			run(client, "note.add", {{"part", part}, {"notes", std::move(list)}});
		}

		ObjectId addLayer(Json filter = Json::object())
		{
			filter["folder"] = folder;
			filter["instrument"] = "noteProbe";
			return run(client, "layered.addLayer", filter).at("track").at("id").get<ObjectId>();
		}

		Json project() { return run(client, "project.get"); }
		Json list() { return run(client, "layered.list").at("layered").at(0); }

		ObjectId channelOf(ObjectId track)
		{
			const Json all = project();
			for (const Json& item : all.at("tracks"))
				if (item.at("id") == track)
					return item.at("channel").get<ObjectId>();
			return 0;
		}

		// The notes a layer plays, from the render snapshot.
		std::vector<RenderNote> notes(ObjectId track)
		{
			const ObjectId channel = channelOf(track);
			for (const RenderChannel& render : engine.renderSnapshots().acquire().channels)
				if (render.id == channel)
					return render.notes;
			return {};
		}

		static std::vector<int> pitches(const std::vector<RenderNote>& notes)
		{
			std::vector<int> result;
			result.reserve(notes.size());
			for (const RenderNote& note : notes)
				result.push_back(note.pitch);
			return result;
		}

		Engine engine{gnubase::audio::makeBackends()};
		Client client{engine};
		ObjectId folder = 0;
		ObjectId source = 0;
		ObjectId part = 0;
		std::vector<ObjectId> layers;
	};
}

TEST_CASE("layered.create makes a folder with a group channel, the MIDI source and the layers in order", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	const ObjectId first = run(client, "track.add", {{"type", "instrument"}}).at("track").at("id").get<ObjectId>();
	const ObjectId second = run(client, "track.add", {{"type", "instrument"}}).at("track").at("id").get<ObjectId>();
	const Json created = run(client, "layered.create", {{"name", "Pad"}, {"layers", {second, first}}});
	const auto folder = created.at("folder").at("id").get<ObjectId>();
	CHECK(created.at("folder").at("name") == "Pad");
	CHECK(created.at("folder").at("channel") != 0); // the group channel that sums the layers
	const Json layered = created.at("layered").at(0);
	REQUIRE(layered.at("folder") == folder);
	REQUIRE(layered.at("layers").size() == 2);
	CHECK(layered.at("layers").at(0).at("track") == second);
	CHECK(layered.at("layers").at(1).at("track") == first);
	CHECK(layered.at("layers").at(0).at("keyLow") == 0);
	CHECK(layered.at("layers").at(0).at("keyHigh") == 127);
	CHECK(layered.at("layers").at(0).at("velocityLow") == 1);
	CHECK(layered.at("layers").at(0).at("channels").size() == 16);

	const Json project = run(client, "project.get");
	std::map<ObjectId, Json> tracks;
	for (const Json& track : project.at("tracks"))
		tracks[track.at("id").get<ObjectId>()] = track;
	CHECK(tracks.at(layered.at("source").get<ObjectId>()).at("type") == "midi");
	for (const ObjectId id : {layered.at("source").get<ObjectId>(), first, second})
		CHECK(tracks.at(id).at("parent") == folder);
	for (const ObjectId id : {first, second}) // the layers play through the group channel
	{
		const Json channel = run(client, "project.get").at("channels");
		for (const Json& each : channel)
			if (each.at("id") == tracks.at(id).at("channel"))
				CHECK(each.at("output") == created.at("folder").at("channel"));
	}
	CHECK(project.at("layered") == created.at("layered"));

	run(client, "history.undo");
	CHECK(run(client, "layered.list").at("layered").empty());
	run(client, "history.redo");
	CHECK(run(client, "layered.list").at("layered") == created.at("layered"));

	CHECK_THAT(reject(client, "layered.create", {{"layers", {first}}}), ContainsSubstring("layer"));
	CHECK_THAT(reject(client, "layered.create", {{"source", first}}), ContainsSubstring("MIDI"));
}

TEST_CASE("a note reaches exactly the layers whose ranges include it, transposed, at the same sample", "[unit]")
{
	// Beats 0 to 4: key 40 soft, 60 soft, 80 soft, 60 loud, 60 soft on MIDI channel 2.
	Stack stack({{40, 0.5, 0}, {60, 0.5, 0}, {80, 0.5, 0}, {60, 0.9, 0}, {60, 0.5, 1}}, 0);
	const ObjectId low = stack.addLayer({{"keyHigh", 59}});
	const ObjectId high = stack.addLayer({{"keyLow", 60}, {"transpose", 12}});
	const ObjectId loud = stack.addLayer({{"velocityLow", 100}});
	const ObjectId second = stack.addLayer({{"channels", {2}}});
	const ObjectId all = stack.addLayer();

	CHECK(Stack::pitches(stack.notes(low)) == std::vector<int>{40});
	CHECK(Stack::pitches(stack.notes(high)) == std::vector<int>{72, 92, 72, 72});
	CHECK(Stack::pitches(stack.notes(loud)) == std::vector<int>{60});
	CHECK(Stack::pitches(stack.notes(second)) == std::vector<int>{60});
	CHECK(Stack::pitches(stack.notes(all)) == std::vector<int>{40, 60, 80, 60, 60});
	// Each starts where the part's note does, whichever layer plays it.
	const std::vector<RenderNote> every = stack.notes(all);
	CHECK(stack.notes(loud).at(0).start == every.at(3).start);
	CHECK(stack.notes(second).at(0).start == every.at(4).start);
	CHECK(stack.notes(low).at(0).start == every.at(0).start);
	CHECK(stack.notes(high).at(1).start == every.at(2).start);
	CHECK(stack.notes(high).at(1).end == every.at(2).end);

	// A note transposed beyond 0 to 127 plays nothing.
	run(stack.client, "layered.setLayer", {{"folder", stack.folder}, {"track", high}, {"transpose", 40}});
	CHECK(Stack::pitches(stack.notes(high)) == std::vector<int>{100, 120, 100, 100});
}

TEST_CASE("changing a layer's filter changes only what it plays, from the next snapshot", "[unit]")
{
	Stack stack({{40, 0.5, 0}, {80, 0.5, 0}}, 2);
	CHECK(Stack::pitches(stack.notes(stack.layers[0])) == std::vector<int>{40, 80});
	run(stack.client, "layered.setLayer", {{"folder", stack.folder}, {"track", stack.layers[0]}, {"keyHigh", 50}});
	CHECK(Stack::pitches(stack.notes(stack.layers[0])) == std::vector<int>{40});
	CHECK(Stack::pitches(stack.notes(stack.layers[1])) == std::vector<int>{40, 80});
	const Json layer = stack.list().at("layers").at(0);
	CHECK(layer.at("keyHigh") == 50);
	CHECK(layer.at("keyLow") == 0);
	run(stack.client, "history.undo");
	CHECK(Stack::pitches(stack.notes(stack.layers[0])) == std::vector<int>{40, 80});

	CHECK_THAT(reject(stack.client, "layered.setLayer",
				   {{"folder", stack.folder}, {"track", stack.layers[0]}, {"keyLow", 100}, {"keyHigh", 10}}),
		ContainsSubstring("keyLow"));
	CHECK_THAT(reject(stack.client, "layered.setLayer", {{"folder", stack.folder}, {"track", stack.source}}),
		ContainsSubstring("no layer"));
	CHECK_THAT(reject(stack.client, "layered.setLayer", {{"folder", stack.layers[0]}, {"track", stack.layers[0]}}),
		ContainsSubstring("no layered instrument"));
}

TEST_CASE("the source's mute button mutes its layers; a layer's own buttons are its channel's", "[unit]")
{
	Stack stack({{60, 0.5, 0}}, 2);
	const ObjectId sourceChannel = stack.channelOf(stack.source);
	run(stack.client, "channel.set", {{"channel", sourceChannel}, {"mute", true}});
	CHECK(stack.notes(stack.layers[0]).empty());
	CHECK(stack.notes(stack.layers[1]).empty());
	run(stack.client, "channel.set", {{"channel", sourceChannel}, {"mute", false}});
	// Soloing a layer leaves the other one's notes in place: its strip is silent, not its sequence.
	run(stack.client, "channel.set", {{"channel", stack.channelOf(stack.layers[0])}, {"solo", true}});
	CHECK(stack.notes(stack.layers[0]).size() == 1);
	CHECK(stack.notes(stack.layers[1]).size() == 1);
	run(stack.client, "track.set", {{"track", stack.source}, {"enabled", false}});
	CHECK(stack.notes(stack.layers[0]).empty());
}

TEST_CASE("layers are added, moved, replaced and removed, each in one undo step", "[unit]")
{
	Stack stack({{60, 0.5, 0}}, 2);
	const ObjectId existing =
		run(stack.client, "track.add", {{"type", "instrument"}}).at("track").at("id").get<ObjectId>();
	std::vector<Json> states = {stack.list()};
	const auto position = [&] { return run(stack.client, "history.get").at("position").get<int>(); };
	const int first = position();
	const auto step = [&](const std::string& command, Json parameters)
	{
		parameters["folder"] = stack.folder;
		const int before = position();
		run(stack.client, command, std::move(parameters));
		CHECK(position() == before + 1); // one undo step
		states.push_back(stack.list());
	};
	const auto order = [&]
	{
		std::vector<ObjectId> tracks;
		const Json layered = stack.list();
		for (const Json& layer : layered.at("layers"))
			tracks.push_back(layer.at("track").get<ObjectId>());
		return tracks;
	};
	const ObjectId made = stack.addLayer({{"index", 0}});
	CHECK(position() == first + 1);
	states.push_back(stack.list());
	CHECK(order() == std::vector<ObjectId>{made, stack.layers[0], stack.layers[1]});
	step("layered.moveLayer", {{"track", made}, {"index", 2}});
	CHECK(order() == std::vector<ObjectId>{stack.layers[0], stack.layers[1], made});
	step("layered.replaceLayer", {{"track", stack.layers[0]}, {"instrument", "drumMachine"}});
	const Json channels = stack.project().at("channels");
	for (const Json& channel : channels)
		if (channel.at("id") == stack.channelOf(stack.layers[0]))
			CHECK(channel.at("instrument") == "drumMachine");
	step("layered.addLayer", {{"track", existing}, {"keyLow", 10}});
	CHECK(stack.list().at("layers").at(3).at("keyLow") == 10);
	step("layered.removeLayer", {{"track", existing}, {"keepTrack", true}});
	CHECK(order().size() == 3);
	step("layered.removeLayer", {{"track", made}});
	CHECK(order() == std::vector<ObjectId>{stack.layers[0], stack.layers[1]});
	const Json tracks = stack.project().at("tracks");
	for (const Json& track : tracks)
		CHECK(track.at("id") != made);
	CHECK(stack.notes(stack.layers[1]).size() == 1);

	// Undo takes every step back, redo does it again.
	for (size_t i = states.size() - 1; i > 0; --i)
	{
		run(stack.client, "history.undo");
		CHECK(stack.list() == states[i - 1]);
	}
	for (size_t i = 1; i < states.size(); ++i)
	{
		run(stack.client, "history.redo");
		CHECK(stack.list() == states[i]);
	}

	CHECK_THAT(reject(stack.client, "layered.addLayer", {{"folder", stack.folder}}), ContainsSubstring("track or"));
	CHECK_THAT(reject(stack.client, "layered.addLayer", {{"folder", stack.folder}, {"track", stack.layers[0]}}),
		ContainsSubstring("already"));
	CHECK_THAT(reject(stack.client, "layered.moveLayer", {{"folder", stack.folder}, {"track", existing}, {"index", 0}}),
		ContainsSubstring("no layer"));
}

TEST_CASE("removing the source dissolves a layered instrument; removing a layer or the folder updates it", "[unit]")
{
	Stack stack({{60, 0.5, 0}}, 2);
	run(stack.client, "track.remove", {{"track", stack.layers[0]}});
	CHECK(stack.list().at("layers").size() == 1);
	run(stack.client, "history.undo");
	CHECK(stack.list().at("layers").size() == 2);
	run(stack.client, "track.remove", {{"track", stack.source}});
	CHECK(run(stack.client, "layered.list").at("layered").empty());
	CHECK(stack.project().at("layered").empty());
	run(stack.client, "history.undo");
	CHECK(stack.list().at("layers").size() == 2);
	run(stack.client, "track.remove", {{"track", stack.folder}});
	CHECK(run(stack.client, "layered.list").at("layered").empty());
}

TEST_CASE("track.removeEmpty keeps the tracks of a layered instrument", "[unit]")
{
	Stack stack({{60, 0.5, 0}}, 2);
	const Json removed = run(stack.client, "track.removeEmpty");
	CHECK(removed.at("tracks").empty());
	CHECK(stack.list().at("layers").size() == 2);
}

TEST_CASE("layered.split turns the layers into instrument tracks that hold copies of the parts", "[unit]")
{
	Stack stack({{40, 0.5, 0}, {80, 0.5, 0}}, 0);
	const ObjectId low = stack.addLayer({{"keyHigh", 59}});
	const ObjectId high = stack.addLayer({{"keyLow", 60}, {"transpose", -12}});
	const Json split = run(stack.client, "layered.split", {{"folder", stack.folder}});
	CHECK(split.at("layered").empty());
	const Json project = stack.project();
	std::map<ObjectId, std::vector<int>> pitches;
	for (const Json& part : project.at("midiParts"))
		for (const Json& note : part.at("notes"))
			pitches[part.at("track").get<ObjectId>()].push_back(note.at("pitch").get<int>());
	CHECK(pitches.at(low) == std::vector<int>{40});
	CHECK(pitches.at(high) == std::vector<int>{68});
	CHECK(pitches.count(stack.source) == 0);
	for (const Json& track : project.at("tracks"))
		CHECK(track.at("id") != stack.source);
	// What plays is what played: each layer's own notes.
	CHECK(Stack::pitches(stack.notes(low)) == std::vector<int>{40});
	CHECK(Stack::pitches(stack.notes(high)) == std::vector<int>{68});

	run(stack.client, "history.undo");
	CHECK(stack.list().at("layers").size() == 2);
	CHECK(Stack::pitches(stack.notes(high)) == std::vector<int>{92 - 24});
	const Json restored = stack.project().at("midiParts");
	for (const Json& part : restored)
		CHECK(part.at("track") == stack.source);
}

TEST_CASE("a layered instrument is saved and loaded, and other applications see a group of instrument tracks",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Stack stack({{40, 0.5, 0}, {80, 0.5, 0}}, 0);
	stack.addLayer({{"keyHigh", 59}});
	stack.addLayer({{"keyLow", 60}, {"transpose", -12}});
	const Json before = stack.list();
	const std::string file = (dir.path() / "layered.dawproject").u8string();
	run(stack.client, "project.save", {{"path", file}});

	run(stack.client, "project.new");
	run(stack.client, "project.load", {{"path", file}});
	CHECK(stack.list() == before);
	CHECK(Stack::pitches(stack.notes(before.at("layers").at(1).at("track").get<ObjectId>())) == std::vector<int>{68});

	// Without GNUbase's entry the file is a folder of instrument tracks, each with the part's notes it plays.
	std::map<std::string, std::string> entries = gnubase::test::readZip(file);
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string other = (dir.path() / "other.dawproject").u8string();
	gnubase::test::writeZip(other, entries);
	run(stack.client, "project.new");
	run(stack.client, "project.load", {{"path", other}});
	const Json loaded = stack.project();
	CHECK(loaded.at("layered").empty());
	std::map<ObjectId, std::string> names;
	for (const Json& track : loaded.at("tracks"))
		names[track.at("id").get<ObjectId>()] = track.at("type").get<std::string>();
	std::vector<std::vector<int>> instrumentParts;
	for (const Json& part : loaded.at("midiParts"))
	{
		std::vector<int> notes;
		for (const Json& note : part.at("notes"))
			notes.push_back(note.at("pitch").get<int>());
		std::sort(notes.begin(), notes.end());
		if (names.at(part.at("track").get<ObjectId>()) == "instrument")
			instrumentParts.push_back(notes);
	}
	std::sort(instrumentParts.begin(), instrumentParts.end());
	CHECK(instrumentParts == std::vector<std::vector<int>>{{40}, {68}});
}

TEST_CASE(
	"layers made of drum machines render bit-identical sound for any number of processing threads", "[integration]")
{
	const auto render = [](int threads)
	{
		Engine engine(gnubase::audio::makeBackends());
		Client client(engine);
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 3}});
		const ObjectId kick = run(client, "drum.create").at("track").at("id").get<ObjectId>();
		const ObjectId snare = run(client, "drum.create").at("track").at("id").get<ObjectId>();
		const ObjectId hat = run(client, "drum.create").at("track").at("id").get<ObjectId>();
		const ObjectId folder =
			run(client, "layered.create", {{"layers", {kick, snare, hat}}}).at("folder").at("id").get<ObjectId>();
		const ObjectId source = run(client, "layered.list").at("layered").at(0).at("source").get<ObjectId>();
		run(client, "layered.setLayer", {{"folder", folder}, {"track", kick}, {"keyHigh", 37}});
		run(client, "layered.setLayer", {{"folder", folder}, {"track", snare}, {"keyLow", 38}, {"keyHigh", 41}});
		run(client, "layered.setLayer", {{"folder", folder}, {"track", hat}, {"keyLow", 42}, {"transpose", 2}});
		const ObjectId part =
			run(client, "midiPart.add", {{"track", source}, {"position", 0}, {"length", 4 * g_beatTicks}})
				.at("part")
				.at("id")
				.get<ObjectId>();
		Json notes = Json::array();
		int64_t position = 0;
		for (const int pitch : {36, 38, 42, 36, 46, 38, 44, 36})
		{
			notes.push_back({{"position", position}, {"length", g_beatTicks / 4}, {"pitch", pitch}, {"velocity", 0.8}});
			position += g_beatTicks / 2;
		}
		run(client, "note.add", {{"part", part}, {"notes", notes}});
		run(client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 2 * g_beat}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 2 * g_beat}})
			.at("samples")
			.get<std::vector<float>>();
	};
	const std::vector<float> one = render(1);
	REQUIRE(one.size() == static_cast<size_t>(2 * g_beat));
	CHECK(std::any_of(one.begin(), one.end(), [](float sample) { return std::abs(sample) > 0.01F; }));
	CHECK(render(2) == one);
	CHECK(render(8) == one);
}
