// SPDX-License-Identifier: GPL-3.0-or-later
// Layered instruments (#1854, docs/features/layered-instruments.md): several instrument tracks played from the parts of
// one MIDI track, each through a filter of its own.
#include "engine/audiofile/audiofile.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/midi/midivalues.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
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
	run(stack.client, "history.redo");
	CHECK(Stack::pitches(stack.notes(stack.layers[0])) == std::vector<int>{40});
	CHECK(stack.list().at("layers").at(0).at("keyHigh") == 50);
	run(stack.client, "history.undo");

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

TEST_CASE("a layer's filter sees a note through the source's modifiers; the layer's own apply to what passes", "[unit]")
{
	// Key 50 at velocity 0.5 plays through the source's modifiers as key 62, 20 louder.
	Stack stack({{50, 0.5, 0}}, 0);
	run(stack.client, "channel.set",
		{{"channel", stack.channelOf(stack.source)}, {"modifiers", {{"transpose", 12}, {"velocityShift", 20}}}});
	const auto modify = [&stack](ObjectId layer, Json modifiers)
	{ run(stack.client, "channel.set", {{"channel", stack.channelOf(layer)}, {"modifiers", std::move(modifiers)}}); };
	const ObjectId below = stack.addLayer({{"keyHigh", 59}});
	const ObjectId plain = stack.addLayer({{"keyLow", 60}});
	const ObjectId loud = stack.addLayer({{"velocityLow", 80}});
	const ObjectId soft = stack.addLayer({{"velocityHigh", 70}});
	// Its own transposition lifts 62 to 69 after the range let it pass; it doesn't move the note into or out of it.
	const ObjectId lifted = stack.addLayer({{"keyLow", 60}, {"keyHigh", 62}});
	modify(lifted, {{"transpose", 7}});
	const ObjectId lowered = stack.addLayer({{"keyHigh", 59}});
	modify(lowered, {{"transpose", -12}});
	const ObjectId quiet = stack.addLayer();
	modify(quiet, {{"velocityShift", -30}});

	CHECK(Stack::pitches(stack.notes(below)).empty());
	CHECK(Stack::pitches(stack.notes(plain)) == std::vector<int>{62});
	CHECK(Stack::pitches(stack.notes(loud)) == std::vector<int>{62});
	CHECK(Stack::pitches(stack.notes(soft)).empty());
	CHECK(Stack::pitches(stack.notes(lifted)) == std::vector<int>{69});
	CHECK(Stack::pitches(stack.notes(lowered)).empty());
	REQUIRE(stack.notes(quiet).size() == 1);
	REQUIRE(stack.notes(plain).size() == 1);
	CHECK(gnubase::engine::midi::velocityToMidi1(stack.notes(plain).at(0).velocity) -
			gnubase::engine::midi::velocityToMidi1(stack.notes(quiet).at(0).velocity) ==
		30);
}

TEST_CASE("changing a filter while notes and a pedal are held leaves no note or pedal hanging", "[unit]")
{
	Stack stack({{36, 0.5, 0}}, 3);
	// Two notes and the sustain pedal, held from beat 1 to beat 6 on MIDI channel 1.
	run(stack.client, "note.add",
		{{"part", stack.part},
			{"notes",
				{{{"position", g_beatTicks}, {"length", 5 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					 {"channel", 0}},
					{{"position", g_beatTicks}, {"length", 5 * g_beatTicks}, {"pitch", 72}, {"velocity", 0.5},
						{"channel", 0}}}}});
	run(stack.client, "controller.add",
		{{"part", stack.part},
			{"controllers",
				{{{"position", g_beatTicks}, {"number", 64}, {"value", 1.0}, {"channel", 0}},
					{{"position", 6 * g_beatTicks}, {"number", 64}, {"value", 0.0}, {"channel", 0}}}}});
	const auto change = GENERATE(Json{{"keyLow", 100}}, Json{{"keyHigh", 50}}, Json{{"transpose", 100}},
		Json{{"channels", {2}}}, Json{{"velocityLow", 100}});
	INFO("change " << change.dump());
	// The third layer, which keeps passing everything, is the control.
	std::map<ObjectId, std::vector<std::pair<int, int>>> messages; // by channel: status and data
	run(stack.client, "midi.capture", {{"start", true}});
	run(stack.client, "transport.play");
	run(stack.client, "audio.render", {{"frames", 3 * g_beat}}); // the notes and the pedal are down
	for (const ObjectId layer : {stack.layers[0], stack.layers[1]})
	{
		Json filter = change;
		filter["folder"] = stack.folder;
		filter["track"] = layer;
		run(stack.client, "layered.setLayer", filter);
	}
	run(stack.client, "audio.render", {{"frames", 5 * g_beat}}); // past the notes' end and the pedal's release
	const Json captured = run(stack.client, "midi.capture");
	for (const Json& message : captured.at("captured"))
	{
		const std::vector<int> bytes = message.at("bytes").get<std::vector<int>>();
		const int status = bytes.at(0) & 0xF0;
		const int data = bytes.size() > 2 ? bytes.at(2) : 0;
		if (status == 0x90 && data > 0)
			messages[message.at("channel").get<ObjectId>()].emplace_back(0x90, bytes.at(1));
		else if (status == 0x80 || status == 0x90)
			messages[message.at("channel").get<ObjectId>()].emplace_back(0x80, bytes.at(1));
		else if (status == 0xB0 && bytes.at(1) == 64)
			messages[message.at("channel").get<ObjectId>()].emplace_back(0xB0, data >= 64 ? 1 : 0);
	}
	for (const ObjectId layer : stack.layers)
	{
		std::map<int, int> held;
		int pedal = 0;
		for (const auto& [status, data] : messages[stack.channelOf(layer)])
		{
			if (status == 0x90)
				++held[data];
			else if (status == 0x80)
				--held[data];
			else
				pedal = data;
		}
		for (const auto& [key, count] : held)
			CHECK(count == 0);
		CHECK(pedal == 0);
	}
}

namespace
{
	// The captured messages since the last capture as {position, status, data 1}, of one channel. A note-on of velocity
	// 0 counts as a note-off.
	std::vector<std::array<int, 3>> captured(const Json& messages, ObjectId channel)
	{
		std::vector<std::array<int, 3>> result;
		for (const Json& message : messages)
			if (message.at("channel") == channel)
			{
				const std::vector<int> bytes = message.at("bytes").get<std::vector<int>>();
				const bool ends = (bytes[0] & 0xF0) == 0x90 && bytes.at(2) == 0;
				result.push_back({message.at("position").get<int>(), ends ? bytes[0] - 0x10 : bytes[0], bytes.at(1)});
			}
		return result;
	}
}

TEST_CASE("what is played into the source reaches the layers whose filter passes it, and ends where it went", "[unit]")
{
	using Messages = std::vector<std::array<int, 3>>;
	Stack stack({}, 0);
	const ObjectId low = stack.addLayer({{"keyHigh", 59}});
	const ObjectId high = stack.addLayer({{"keyLow", 60}, {"transpose", 12}, {"channels", {1}}});
	const ObjectId source = stack.channelOf(stack.source);
	// The filter sees the key as the source's modifiers play it, two semitones up; the layer's own come after it.
	run(stack.client, "channel.set", {{"channel", source}, {"modifiers", {{"transpose", 2}}}});
	run(stack.client, "channel.set", {{"channel", stack.channelOf(low)}, {"modifiers", {{"transpose", 1}}}});
	run(stack.client, "midi.capture", {{"start", true}});
	uint64_t position = run(stack.client, "audio.get").at("position").get<uint64_t>();
	const uint64_t start = position;
	const auto play = [&](std::vector<std::vector<int>> messages, bool direct = false)
	{
		Json list = Json::array();
		for (std::vector<int>& bytes : messages)
			list.push_back({{"position", position + 10}, {"bytes", std::move(bytes)}});
		run(stack.client, "midi.inject", {{"channel", source}, {"messages", list}, {"direct", direct}});
		run(stack.client, "audio.render", {{"frames", 64}});
		position += 64;
		return run(stack.client, "midi.capture").at("captured");
	};
	const auto at = [start](int block) { return static_cast<int>(start) + (block * 64) + 10; };

	Json heard = play({{0x90, 40, 100}, {0x90, 58, 100}, {0x91, 70, 100}, {0xB0, 64, 127}});
	CHECK(captured(heard, stack.channelOf(low)) == Messages{{at(0), 0x90, 43}, {at(0), 0xB0, 64}});
	CHECK(captured(heard, stack.channelOf(high)) == Messages{{at(0), 0x90, 72}, {at(0), 0xB0, 64}});
	// A filter that no longer passes them, and another transposition, leave the held notes and the pedal to their ends.
	run(stack.client, "layered.setLayer", {{"folder", stack.folder}, {"track", low}, {"keyLow", 50}});
	run(stack.client, "layered.setLayer",
		{{"folder", stack.folder}, {"track", high}, {"transpose", 0}, {"channels", {2}}});
	heard = play({{0x80, 40, 0}, {0x80, 58, 0}, {0xB0, 64, 0}});
	CHECK(captured(heard, stack.channelOf(low)) == Messages{{at(1), 0x80, 43}, {at(1), 0xB0, 64}});
	CHECK(captured(heard, stack.channelOf(high)) == Messages{{at(1), 0x80, 72}, {at(1), 0xB0, 64}});

	// What is played straight to the source's instrument, as an editor's acoustic feedback, passes the filters too.
	heard = play({{0x91, 70, 100}, {0x90, 52, 100}}, true);
	CHECK(captured(heard, stack.channelOf(low)) == Messages{{at(2), 0x90, 52}});
	CHECK(captured(heard, stack.channelOf(high)) == Messages{{at(2), 0x91, 70}});
	play({{0x81, 70, 0}, {0x80, 52, 0}}, true);

	// The source's mute button, and a layer that leaves, end what is held.
	play({{0x91, 80, 100}, {0x90, 50, 100}});
	SECTION("the source is muted")
	{
		run(stack.client, "channel.set", {{"channel", source}, {"mute", true}});
	}
	SECTION("the layers leave")
	{
		for (const ObjectId layer : {low, high})
			run(stack.client, "layered.removeLayer", {{"folder", stack.folder}, {"track", layer}, {"keepTrack", true}});
	}
	heard = play({{0x90, 55, 100}});
	const int block = static_cast<int>(start) + (5 * 64);
	CHECK(captured(heard, stack.channelOf(low)) == Messages{{block, 0x80, 53}});
	CHECK(captured(heard, stack.channelOf(high)) == Messages{{block, 0x81, 82}});
}

TEST_CASE("track.duplicate of a layered instrument's folder makes another one", "[unit]")
{
	Stack stack({{40, 0.5, 0}, {80, 0.5, 0}}, 0);
	stack.addLayer({{"keyHigh", 59}});
	stack.addLayer({{"keyLow", 60}, {"transpose", 12}});
	const ObjectId copy =
		run(stack.client, "track.duplicate", {{"track", stack.folder}}).at("track").at("id").get<ObjectId>();
	const Json layered = run(stack.client, "layered.list").at("layered");
	REQUIRE(layered.size() == 2);
	CHECK(layered.at(1).at("folder") == copy);
	CHECK(layered.at(1).at("source") != stack.source);
	REQUIRE(layered.at(1).at("layers").size() == 2);
	CHECK(layered.at(1).at("layers").at(0).at("keyHigh") == 59);
	// It plays the copy of the part.
	CHECK(Stack::pitches(stack.notes(layered.at(1).at("layers").at(1).at("track").get<ObjectId>())) ==
		std::vector<int>{92});
	run(stack.client, "history.undo");
	CHECK(run(stack.client, "layered.list").at("layered").size() == 1);
	// A layer alone is an ordinary track again.
	run(stack.client, "track.duplicate", {{"track", stack.list().at("layers").at(0).at("track")}});
	CHECK(run(stack.client, "layered.list").at("layered").size() == 1);
	CHECK(stack.list().at("layers").size() == 2);
}

TEST_CASE("a track preset and a track archive keep a whole layered instrument", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const auto source = run(client, "track.add", {{"type", "midi"}}).at("track").at("id").get<ObjectId>();
	const auto folder =
		run(client, "layered.create", {{"name", "Pad"}, {"source", source}}).at("folder").at("id").get<ObjectId>();
	run(client, "layered.addLayer", {{"folder", folder}, {"instrument", "testSynth"}, {"keyLow", 60}});
	run(client, "layered.addLayer", {{"folder", folder}, {"instrument", "noteProbe"}, {"transpose", -12}});
	const auto part = run(client, "midiPart.add", {{"track", source}, {"position", 0}, {"length", g_beatTicks}})
						  .at("part")
						  .at("id")
						  .get<ObjectId>();
	run(client, "note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", 1000}, {"pitch", 60}, {"velocity", 0.5}}}}});
	const auto filters = [](const Json& layered)
	{
		std::vector<std::pair<int, int>> result;
		for (const Json& layer : layered.at("layers"))
			result.emplace_back(layer.at("keyLow").get<int>(), layer.at("transpose").get<int>());
		return result;
	};
	const std::vector<std::pair<int, int>> expected = {{60, 0}, {0, -12}};

	// The preset takes the source along, which is outside the folder, without its part.
	run(client, "track.savePreset", {{"tracks", {folder}}, {"name", "Stack"}});
	CHECK_THAT(reject(client, "track.loadPreset", {{"tracks", {folder}}, {"name", "Stack"}}),
		ContainsSubstring("layered instrument"));
	run(client, "track.addFromPreset", {{"name", "Stack"}});
	Json layered = run(client, "layered.list").at("layered");
	REQUIRE(layered.size() == 2);
	CHECK(filters(layered.at(1)) == expected);
	CHECK(run(client, "project.get").at("midiParts").size() == 1);
	run(client, "history.undo");
	CHECK(run(client, "layered.list").at("layered").size() == 1);

	const std::string archive = (dir.path() / "stack.dawproject").u8string();
	run(client, "track.export", {{"tracks", {source, folder}}, {"path", archive}});
	run(client, "project.new");
	run(client, "track.import", {{"path", archive}});
	layered = run(client, "layered.list").at("layered");
	REQUIRE(layered.size() == 1);
	CHECK(filters(layered.at(0)) == expected);
	// Once, on the source: the layers play it from there.
	const Json parts = run(client, "project.get").at("midiParts");
	REQUIRE(parts.size() == 1);
	CHECK(parts.at(0).at("track") == layered.at(0).at("source"));
}

TEST_CASE("a layer's complete signal path holds the notes of the source's part", "[integration]")
{
	Stack stack({{60}, {60}}, 0);
	const ObjectId layer =
		run(stack.client, "layered.addLayer", {{"folder", stack.folder}, {"instrument", "testSynth"}})
			.at("track")
			.at("id")
			.get<ObjectId>();
	const gnubase::test::TempDir dir;
	Client remote(stack.engine, "remote");
	const Json job = gnubase::test::whileHeld(stack.engine, stack.client, "track.renderInPlace",
		{{"tracks", {layer}}, {"processing", "completeSignalPath"}, {"tail", 0}, {"folder", dir.path().u8string()}},
		[&](uint64_t)
		{
			CHECK_THAT(reject(remote, "midiPart.set", {{"part", stack.part}, {"transpose", 1}}),
				ContainsSubstring("being rendered"));
		});
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	std::string path;
	const Json project = stack.project();
	for (const Json& media : project.at("media"))
		if (media.at("id") == job.at("result").at("media").at(0))
			path = media.at("path").get<std::string>();
	const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
	std::vector<float> samples(static_cast<size_t>(reader->info().frames * reader->info().channels));
	REQUIRE(reader->read(samples.data(), static_cast<size_t>(reader->info().frames)) > static_cast<size_t>(g_beat));
	CHECK(std::any_of(samples.begin(), samples.end(), [](float sample) { return std::abs(sample) > 0.01F; }));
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
	// The track list and the mixer show the order the layers sum in.
	const auto listed = [&]
	{
		std::vector<ObjectId> tracks;
		const Json all = stack.project().at("tracks");
		for (const Json& track : all)
			if (track.at("parent") == stack.folder && track.at("id") != stack.source)
				tracks.push_back(track.at("id").get<ObjectId>());
		return tracks;
	};
	CHECK(listed() == order());
	step("layered.moveLayer", {{"track", made}, {"index", 2}});
	CHECK(order() == std::vector<ObjectId>{stack.layers[0], stack.layers[1], made});
	CHECK(listed() == order());
	step("layered.moveLayer", {{"track", made}, {"index", 1}});
	CHECK(order() == std::vector<ObjectId>{stack.layers[0], made, stack.layers[1]});
	CHECK(listed() == order());
	step("layered.moveLayer", {{"track", made}, {"index", 2}});
	step("layered.replaceLayer", {{"track", stack.layers[0]}, {"instrument", "drumMachine"}});
	const Json channels = stack.project().at("channels");
	for (const Json& channel : channels)
		if (channel.at("id") == stack.channelOf(stack.layers[0]))
			CHECK(channel.at("instrument") == "drumMachine");
	step("layered.addLayer", {{"track", existing}, {"keyLow", 10}, {"index", 1}});
	CHECK(stack.list().at("layers").at(1).at("keyLow") == 10);
	CHECK(listed() == order());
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

TEST_CASE("layered.moveLayer brings a layer's track back into the folder when track.move took it out", "[unit]")
{
	Stack stack({{60, 0.5, 0}}, 3);
	const auto listed = [&]
	{
		std::vector<ObjectId> tracks;
		const Json all = stack.project().at("tracks");
		for (const Json& track : all)
			if (track.at("parent") == stack.folder && track.at("id") != stack.source)
				tracks.push_back(track.at("id").get<ObjectId>());
		return tracks;
	};
	const auto parentOf = [&](ObjectId id)
	{
		const Json all = stack.project().at("tracks");
		for (const Json& track : all)
			if (track.at("id") == id)
				return track.at("parent").get<ObjectId>();
		return ObjectId{};
	};
	run(stack.client, "track.move", {{"track", stack.layers[1]}, {"parent", 0}, {"index", 0}});
	REQUIRE(parentOf(stack.layers[1]) != stack.folder);
	const Json before = stack.project().at("tracks");
	const Json layersBefore = stack.list();

	run(stack.client, "layered.moveLayer", {{"folder", stack.folder}, {"track", stack.layers[1]}, {"index", 2}});
	CHECK(parentOf(stack.layers[1]) == stack.folder);
	CHECK(listed() == std::vector<ObjectId>{stack.layers[0], stack.layers[2], stack.layers[1]});

	run(stack.client, "history.undo");
	CHECK(parentOf(stack.layers[1]) != stack.folder);
	CHECK(stack.project().at("tracks") == before);
	CHECK(stack.list() == layersBefore);
	run(stack.client, "history.redo");
	CHECK(listed() == std::vector<ObjectId>{stack.layers[0], stack.layers[2], stack.layers[1]});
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
	run(stack.client, "history.redo");
	CHECK(run(stack.client, "layered.list").at("layered").empty());
	CHECK(Stack::pitches(stack.notes(low)) == std::vector<int>{40});
	CHECK(Stack::pitches(stack.notes(high)) == std::vector<int>{68});
}

TEST_CASE("layered.split gives each layer the notes it played: as the source played them, pattern events too", "[unit]")
{
	// Notes 50, 40 and 80 on MIDI channel 1 of a source that plays on channel 2 and whose part is transposed by 12:
	// they play as 62, 52 and 92 on channel 2.
	Stack stack({{50, 0.5, 0}, {40, 0.5, 0}, {80, 0.5, 0}}, 0);
	run(stack.client, "midiPart.set", {{"part", stack.part}, {"transpose", 12}});
	run(stack.client, "channel.set", {{"channel", stack.channelOf(stack.source)}, {"midiChannel", 1}});
	const ObjectId high = stack.addLayer({{"keyLow", 60}});
	const ObjectId second = stack.addLayer({{"channels", {2}}});
	const ObjectId first = stack.addLayer({{"channels", {1}}});
	// A pattern event on the source plays a note on key 70 on its beat 8.
	const Json pattern = run(stack.client, "pattern.add", {{"track", stack.source}}).at("pattern");
	run(stack.client, "pattern.set",
		{{"pattern", pattern.at("id")}, {"length", 8}, {"lanes", {{{"pitch", 70}, {"steps", {{{"index", 0}}}}}}}});
	run(stack.client, "midiPart.add",
		{{"track", stack.source}, {"position", 8 * g_beatTicks}, {"length", 2 * g_beatTicks},
			{"pattern", pattern.at("id")}});

	const auto played = [&](ObjectId track)
	{
		std::vector<int> pitches = Stack::pitches(stack.notes(track));
		std::sort(pitches.begin(), pitches.end());
		return pitches;
	};
	// The transposed key decides, not the stored one, and the source's channel: layer "first" gets nothing.
	const std::vector<int> highBefore = played(high);
	const std::vector<int> secondBefore = played(second);
	CHECK(highBefore == std::vector<int>{62, 70, 92});
	CHECK(secondBefore == std::vector<int>{52, 62, 70, 92});
	CHECK(played(first).empty());

	run(stack.client, "layered.split", {{"folder", stack.folder}});
	CHECK(played(high) == highBefore);
	CHECK(played(second) == secondBefore);
	CHECK(played(first).empty());
	const Json parts = stack.project().at("midiParts");
	for (const Json& part : parts)
		if (part.at("track") != stack.source)
			CHECK(part.at("pattern") == 0);
	run(stack.client, "history.undo");
	CHECK(played(high) == highBefore);
	run(stack.client, "history.redo");
	CHECK(played(high) == highBefore);
}

TEST_CASE("layered.split writes the dynamics into the layers' parts as the source's mapping plays them", "[unit]")
{
	Stack stack({{60, 0.5, 0}, {62, 0.5, 0}}, 1);
	run(stack.client, "controller.add",
		{{"part", stack.part},
			{"controllers", {{{"position", g_beatTicks}, {"type", "dynamics"}, {"dynamics", "p"}}}}});
	run(stack.client, "track.set",
		{{"track", stack.source},
			{"dynamicsMapping",
				{{"active", true}, {"sendVolume", "cc11"}, {"levels", {{"p", {{"velocity", 50}, {"volume", 40}}}}}}}});
	const ObjectId layer = stack.layers.at(0);
	const auto velocities = [&]
	{
		std::vector<int> result;
		for (const RenderNote& note : stack.notes(layer))
			result.push_back(note.velocity);
		return result;
	};
	const std::vector<int> before = velocities();
	REQUIRE(before.size() == 2);
	CHECK(before[1] < before[0]);

	run(stack.client, "layered.split", {{"folder", stack.folder}});
	CHECK(velocities() == before);
	const Json parts = stack.project().at("midiParts");
	const auto part =
		std::find_if(parts.begin(), parts.end(), [layer](const Json& each) { return each.at("track") == layer; });
	REQUIRE(part != parts.end());
	REQUIRE(part->at("controllers").size() == 1);
	CHECK(part->at("controllers").at(0).at("type") == "controller");
	CHECK(part->at("controllers").at(0).at("number") == 11);
	CHECK(part->at("controllers").at(0).at("position") == g_beatTicks);
}

TEST_CASE("a layered instrument is saved and loaded, and other applications see a group of instrument tracks",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	// The part is transposed by 12 and the source plays on MIDI channel 2: notes 50 and 80 play as 62 and 92.
	Stack stack({{50, 0.5, 0}, {80, 0.5, 0}}, 0);
	run(stack.client, "midiPart.set", {{"part", stack.part}, {"transpose", 12}});
	run(stack.client, "channel.set", {{"channel", stack.channelOf(stack.source)}, {"midiChannel", 1}});
	stack.addLayer({{"keyHigh", 59}});
	stack.addLayer({{"keyLow", 60}, {"transpose", -12}});
	stack.addLayer({{"channels", {1}}});
	// The source's lane plays on its channel, so on the first two layers.
	const Json lane = run(stack.client, "automationLane.add",
		{{"track", stack.source}, {"target", {{"type", "controller"}, {"number", 11}, {"channel", 0}}}});
	run(stack.client, "automationPoint.add",
		{{"lane", lane.at("lane").at("id")}, {"points", {{{"position", 0}, {"value", 1.0}}}}});
	const Json before = stack.list();
	const std::string file = (dir.path() / "layered.dawproject").u8string();
	run(stack.client, "project.save", {{"path", file}});

	run(stack.client, "project.new");
	run(stack.client, "project.load", {{"path", file}});
	CHECK(stack.list() == before);
	CHECK(stack.project().at("automation").size() == 1);
	const auto layerTrack = [&before](size_t index)
	{ return before.at("layers").at(index).at("track").get<ObjectId>(); };
	CHECK(Stack::pitches(stack.notes(layerTrack(0))).empty());
	CHECK(Stack::pitches(stack.notes(layerTrack(1))) == std::vector<int>{50, 80});
	CHECK(Stack::pitches(stack.notes(layerTrack(2))).empty());

	// Without GNUbase's entry the file is a group of instrument tracks, each with the part's notes it plays.
	std::map<std::string, std::string> entries = gnubase::test::readZip(file);
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string other = (dir.path() / "other.dawproject").u8string();
	gnubase::test::writeZip(other, entries);
	run(stack.client, "project.new");
	run(stack.client, "project.load", {{"path", other}});
	const Json loaded = stack.project();
	CHECK(loaded.at("layered").empty());
	std::map<ObjectId, Json> tracks;
	for (const Json& track : loaded.at("tracks"))
		tracks[track.at("id").get<ObjectId>()] = track;
	std::vector<std::vector<int>> instrumentParts;
	for (const Json& part : loaded.at("midiParts"))
	{
		std::vector<int> notes;
		for (const Json& note : part.at("notes"))
			notes.push_back(note.at("pitch").get<int>());
		std::sort(notes.begin(), notes.end());
		const Json& track = tracks.at(part.at("track").get<ObjectId>());
		if (track.at("type") != "instrument")
			continue;
		// The instrument tracks are in a folder track with a group channel that sums them.
		const Json& folder = tracks.at(track.at("parent").get<ObjectId>());
		CHECK(folder.at("type") == "folder");
		CHECK(folder.at("channel") != 0);
		if (!notes.empty())
			instrumentParts.push_back(notes);
	}
	std::sort(instrumentParts.begin(), instrumentParts.end());
	CHECK(instrumentParts == std::vector<std::vector<int>>{{38, 68}});
	int lanes = 0;
	for (const Json& each : loaded.at("automation"))
		if (tracks.at(each.at("track").get<ObjectId>()).at("type") == "instrument")
		{
			++lanes;
			CHECK(each.at("target").at("number") == 11);
			CHECK(each.at("target").at("channel") == 1);
			CHECK(each.at("points").size() == 1);
		}
	CHECK(lanes == 2);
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
	gnubase::test::Audio audio;
	audio.samples = one;
	const gnubase::test::AudioDiff diff = gnubase::test::compareWithGolden("layered-drum-layers", audio, 1e-4F);
	INFO(diff.report);
	CHECK(diff.equal);
	CHECK(render(2) == one);
	CHECK(render(8) == one);
}

TEST_CASE("a layered instrument's channels export and freeze whatever tracks are above it", "[integration]")
{
	Stack stack({{60}, {60}}, 0);
	const gnubase::test::TempDir dir;
	run(stack.client, "project.save", {{"path", (dir.path() / "layers.dawproject").u8string()}});
	const ObjectId layer =
		run(stack.client, "layered.addLayer", {{"folder", stack.folder}, {"instrument", "testSynth"}})
			.at("track")
			.at("id")
			.get<ObjectId>();
	const auto finished = [&stack](const std::string& command, const Json& parameters)
	{
		const Json started = run(stack.client, command, parameters);
		const Json job = gnubase::test::waitForJob(stack.client, started.at("job").at("id").get<uint64_t>());
		INFO(command << ": " << job.dump());
		REQUIRE(job.at("state") == "done");
		return job.at("result");
	};
	const auto exported = [&](const Json& parameters)
	{
		Json request = {{"folder", dir.path().u8string()}, {"name", "layers"}, {"start", 0}, {"end", 2 * g_beat},
			{"sampleFormat", "float32"}, {"conflicts", "overwrite"}};
		request.update(parameters);
		const Json result = finished("mixdown.export", request);
		const std::unique_ptr<AudioFileReader> reader =
			AudioFileReader::open(result.at("files").at(0).at("path").get<std::string>());
		std::vector<float> samples(static_cast<size_t>(reader->info().frames * reader->info().channels));
		REQUIRE(reader->read(samples.data(), static_cast<size_t>(reader->info().frames)) > 0);
		return samples;
	};
	const Json folder = {{"channels", {stack.channelOf(stack.folder)}}};
	const std::vector<float> alone = exported(folder);
	CHECK(std::any_of(alone.begin(), alone.end(), [](float sample) { return std::abs(sample) > 0.01F; }));
	const std::vector<float> mix = exported(Json::object());

	const Json above = run(stack.client, "track.add", {{"type", "audio"}, {"index", 0}}).at("track").at("id");
	run(stack.client, "track.add", {{"type", "audio"}, {"index", 0}});
	CHECK(exported(folder) == alone);
	CHECK(exported({{"channels", {stack.channelOf(layer)}}}).size() == alone.size());
	run(stack.client, "track.set", {{"track", above}, {"enabled", false}});
	CHECK(exported(Json::object()) == mix);
	// The source's inserts play in the render, too, which has no source.
	const ObjectId source = stack.channelOf(stack.source);
	const Json chord = {{"slots", {{{"effect", "chordGenerator"}}}}};
	run(stack.client, "channel.set", {{"channel", source}, {"midiInserts", chord}});
	const std::vector<float> chords = exported(folder);
	CHECK(chords != alone);
	// Nor does the layer have the notes itself then, which a render in place and a freeze take their length from.
	const int64_t end = (3 * g_beat) / 2; // of the second note
	finished("track.renderInPlace", {{"tracks", {layer}}, {"tail", 0}});
	int64_t longest = 0;
	const Json project = stack.project();
	for (const Json& event : project.at("audioEvents"))
		longest = std::max(longest, event.at("length").get<int64_t>());
	CHECK(longest >= end);
	run(stack.client, "history.undo");
	finished("track.freeze", {{"tracks", {layer}}});
	const std::vector<float> frozen = exported(folder);
	REQUIRE(frozen.size() == chords.size());
	float difference = 0.0F;
	for (size_t i = 0; i < frozen.size(); ++i)
		difference = std::max(difference, std::abs(frozen[i] - chords[i]));
	CHECK(difference < 1e-4F);
	run(stack.client, "history.undo");
	run(stack.client, "history.undo");
	CHECK(exported(folder) == alone);
	finished("track.freeze", {{"tracks", {layer}}});
	run(stack.client, "audio.render", {{"frames", 256}});
}

namespace
{
	// A MIDI insert of the source: the chord generator with the octave, which plays each note and the one above.
	Json octaves()
	{
		return {{"slots", {{{"effect", "chordGenerator"}, {"parameters", {{"chord", "Octave"}}}}}}};
	}

	// What a channel's instrument gets while the project plays from the start for some frames, from there.
	std::vector<std::array<int, 3>> played(Stack& stack, ObjectId layer, int64_t frames, bool restart = true)
	{
		if (restart)
			run(stack.client, "transport.stop");
		if (restart)
			run(stack.client, "transport.locate", {{"position", 0}});
		const int start = run(stack.client, "audio.get").at("position").get<int>();
		run(stack.client, "midi.capture", {{"start", true}});
		run(stack.client, "transport.play");
		run(stack.client, "audio.render", {{"frames", frames}});
		std::vector<std::array<int, 3>> result =
			captured(run(stack.client, "midi.capture").at("captured"), stack.channelOf(layer));
		for (std::array<int, 3>& message : result)
			message[0] -= start;
		return result;
	}

	using Messages = std::vector<std::array<int, 3>>;
	using Bytes = std::vector<std::vector<int>>;

	// The bytes that a channel's instrument gets while some frames render, after messages played into another channel
	// at once.
	Bytes heard(Stack& stack, ObjectId channel, ObjectId into, const Bytes& messages, int64_t frames = 64)
	{
		const auto position = run(stack.client, "audio.get").at("position").get<uint64_t>();
		run(stack.client, "midi.capture", {{"start", true}});
		Json injected = Json::array();
		for (const std::vector<int>& bytes : messages)
			injected.push_back({{"position", position}, {"bytes", bytes}});
		if (!messages.empty())
			run(stack.client, "midi.inject", {{"channel", into}, {"messages", injected}});
		run(stack.client, "audio.render", {{"frames", frames}});
		Bytes result;
		const Json capture = run(stack.client, "midi.capture");
		for (const Json& message : capture.at("captured"))
			if (message.at("channel") == channel)
				result.push_back(message.at("bytes").get<std::vector<int>>());
		return result;
	}
}

TEST_CASE("a feed that comes plays the source's input as the source does", "[unit]")
{
	Stack stack({}, 0);
	const ObjectId layer = stack.channelOf(stack.addLayer());
	const ObjectId source = stack.channelOf(stack.source);
	SECTION("moved by Live Input")
	{
		// Following the chord track's chords, D#3 (63) plays E3 (64).
		run(stack.client, "chord.add", {{"position", 0}, {"chord", "C"}});
		run(stack.client, "chord.follow", {{"track", stack.source}, {"liveInput", "chords"}});
		CHECK(heard(stack, layer, source, {{0x90, 63, 100}}) == Bytes{{0x90, 64, 100}});
		CHECK(heard(stack, layer, source, {{0x80, 63, 0}}) == Bytes{{0x80, 64, 0}});
		run(stack.client, "channel.set", {{"channel", source}, {"midiInserts", octaves()}});
		CHECK(heard(stack, layer, source, {{0x90, 63, 100}}) == Bytes{{0x90, 64, 100}, {0x90, 76, 100}});
	}
	SECTION("in the sound slot that a remote trigger selected")
	{
		// Up first has one semitone: the slots changed once, so that the source's count of slot changes isn't the one
		// a new sequencer starts with.
		const Json slots = {{{"name", "Arco"}, {"trigger", 36}},
			{{"name", "Up"}, {"trigger", 38}, {"transpose", 2}, {"velocity", 50}, {"channel", 6}}};
		Json first = slots;
		first[1]["transpose"] = 1;
		const Json map =
			run(stack.client, "articulationMap.add", {{"name", "Strings"}, {"slots", first}}).at("map").at("id");
		run(stack.client, "track.set", {{"track", stack.source}, {"articulationMap", map}});
		run(stack.client, "articulationMap.set", {{"map", map}, {"slots", slots}});
		heard(stack, layer, source, {});
		CHECK(heard(stack, layer, source, {{0x90, 38, 100}, {0x80, 38, 0}, {0x90, 64, 100}, {0x80, 64, 0}}) ==
			Bytes{{0x96, 66, 50}, {0x86, 66, 0}});
		run(stack.client, "channel.set", {{"channel", source}, {"midiInserts", octaves()}});
		heard(stack, layer, source, {});
		CHECK(heard(stack, layer, source, {{0x90, 64, 100}}) == Bytes{{0x96, 66, 50}, {0x96, 78, 50}});
		CHECK(heard(stack, layer, source, {{0x80, 64, 0}}) == Bytes{{0x86, 66, 0}, {0x86, 78, 0}});
		CHECK(heard(stack, layer, source, {{0x90, 36, 100}, {0x80, 36, 0}, {0x90, 64, 100}}) ==
			Bytes{{0x90, 64, 100}, {0x90, 76, 100}});
	}
}

TEST_CASE("the notes that a layer gets through its source's inserts are held there", "[unit]")
{
	Stack stack({}, 0);
	const ObjectId layerTrack = stack.addLayer();
	const ObjectId layer = stack.channelOf(layerTrack);
	const ObjectId source = stack.channelOf(stack.source);
	run(stack.client, "channel.set", {{"channel", source}, {"midiInserts", octaves()}});
	SECTION("until an insert of the layer's own comes")
	{
		CHECK(heard(stack, layer, source, {{0x90, 50, 100}}) == Bytes{{0x90, 50, 100}, {0x90, 62, 100}});
		// The arpeggiator, which didn't get the note-ons, drops their note-offs.
		run(stack.client, "channel.set",
			{{"channel", layer}, {"midiInserts", {{"slots", {{{"effect", "arpeggiator"}}}}}}});
		CHECK(heard(stack, layer, source, {}) == Bytes{{0x80, 50, 0}, {0x80, 62, 0}});
		CHECK(heard(stack, layer, source, {{0x80, 50, 0}}).empty());
	}
	SECTION("while a MIDI track that plays the same note there leaves")
	{
		const Json other = run(stack.client, "track.add", {{"type", "midi"}}).at("track");
		run(stack.client, "channel.set", {{"channel", other.at("channel")}, {"output", layer}});
		CHECK(heard(stack, layer, source, {{0x90, 50, 100}}).size() == 2);
		CHECK(heard(stack, layer, other.at("channel").get<ObjectId>(), {{0x90, 50, 100}}).size() == 1);
		const bool stops = GENERATE(false, true);
		INFO("after a stop " << stops);
		if (stops)
		{
			// The instrument ended the note there, so the layer holds none any more.
			run(stack.client, "transport.play");
			run(stack.client, "audio.render", {{"frames", 64}});
			run(stack.client, "transport.stop");
			run(stack.client, "audio.render", {{"frames", 64}});
			CHECK(heard(stack, layer, other.at("channel").get<ObjectId>(), {{0x90, 50, 100}}).size() == 1);
		}
		run(stack.client, "track.remove", {{"track", other.at("id")}});
		CHECK(heard(stack, layer, source, {}) == (stops ? Bytes{{0x80, 50, 0}} : Bytes()));
	}
}

TEST_CASE("a layer that bypasses note expression gets none through the source's inserts", "[unit]")
{
	Stack stack({}, 0);
	const ObjectId plain = stack.addLayer();
	const ObjectId bypassed = stack.addLayer();
	run(stack.client, "noteExpression.set", {{"track", bypassed}, {"bypass", true}});
	run(stack.client, "note.add",
		{{"part", stack.part},
			{"notes",
				{{{"position", 0}, {"length", g_beatTicks}, {"pitch", 60}, {"velocity", 0.5},
					{"expressions", {{{"type", "cc74"}, {"position", 0}, {"value", 0.5}}}}}}}});
	run(stack.client, "channel.set", {{"channel", stack.channelOf(stack.source)}, {"midiInserts", octaves()}});
	const auto expressed = [&stack](ObjectId layer)
	{
		const Messages all = played(stack, layer, g_beat / 2);
		CHECK(std::count_if(all.begin(), all.end(), [](const auto& each) { return each[1] == 0x90; }) == 2);
		return std::any_of(all.begin(), all.end(), [](const auto& each) { return each[1] == 0xB0 && each[2] == 74; });
	};
	CHECK(expressed(plain));
	CHECK_FALSE(expressed(bypassed));
}

TEST_CASE("the source's MIDI inserts play its parts on their way to the layers' filters", "[unit]")
{
	constexpr int half = g_beat / 2;
	Stack stack({{52, 0.5, 0}}, 0);
	const ObjectId low = stack.addLayer({{"keyHigh", 59}});
	const ObjectId high = stack.addLayer({{"keyLow", 60}, {"transpose", 12}});
	const ObjectId late = stack.addLayer({{"keyLow", 60}});
	const ObjectId source = stack.channelOf(stack.source);
	run(stack.client, "channel.set", {{"channel", stack.channelOf(low)}, {"modifiers", {{"transpose", 1}}}});
	run(stack.client, "channel.set", {{"channel", stack.channelOf(late)}, {"delay", 10.0}});
	CHECK(played(stack, high, g_beat).empty());

	const Json before = stack.project();
	run(stack.client, "channel.set", {{"channel", source}, {"midiInserts", octaves()}});
	CHECK(played(stack, low, g_beat) == Messages{{0, 0x90, 53}, {half, 0x80, 53}});
	CHECK(played(stack, high, g_beat) == Messages{{0, 0x90, 76}, {half, 0x80, 76}});
	CHECK(played(stack, late, g_beat) == Messages{{480, 0x90, 64}, {half + 480, 0x80, 64}});
	// Switched off, or above the divider, where it plays the source's input alone, the parts play as they are.
	run(stack.client, "channel.set", {{"channel", source}, {"midiInserts", {{"divider", 1}}}});
	CHECK(played(stack, high, g_beat).empty());
	CHECK(played(stack, low, g_beat) == Messages{{0, 0x90, 53}, {half, 0x80, 53}});
	run(stack.client, "history.undo");
	CHECK(played(stack, high, g_beat).size() == 2);
	run(stack.client, "history.undo");
	CHECK(played(stack, high, g_beat).empty());

	SECTION("a filter change and an insert that goes while a note is held leave none hanging")
	{
		run(stack.client, "history.redo");
		CHECK(played(stack, high, 640) == Messages{{0, 0x90, 76}});
		run(stack.client, "layered.setLayer",
			{{"folder", stack.folder}, {"track", high}, {"transpose", 0}, {"keyLow", 100}});
		SECTION("the filter")
		{
			run(stack.client, "audio.render", {{"frames", g_beat}});
			const Messages after = captured(run(stack.client, "midi.capture").at("captured"), stack.channelOf(high));
			REQUIRE(after.size() == 1);
			CHECK(after[0][1] == 0x80);
			CHECK(after[0][2] == 76);
		}
		SECTION("the insert")
		{
			run(stack.client, "channel.set", {{"channel", source}, {"midiInserts", {{"bypass", true}}}});
			run(stack.client, "audio.render", {{"frames", 64}});
			const Messages after = captured(run(stack.client, "midi.capture").at("captured"), stack.channelOf(high));
			REQUIRE(after.size() == 1);
			CHECK(after[0][1] == 0x80);
			CHECK(after[0][2] == 76);
		}
	}
	SECTION("what is played into the source goes through them with the parts")
	{
		run(stack.client, "history.redo");
		run(stack.client, "transport.stop");
		run(stack.client, "midi.capture", {{"start", true}});
		const auto play = [&](std::vector<int> bytes)
		{
			const auto position = run(stack.client, "audio.get").at("position").get<uint64_t>();
			run(stack.client, "midi.inject",
				{{"channel", source}, {"messages", {{{"position", position}, {"bytes", std::move(bytes)}}}}});
			run(stack.client, "audio.render", {{"frames", 64}});
			Messages heard = captured(run(stack.client, "midi.capture").at("captured"), stack.channelOf(high));
			for (std::array<int, 3>& message : heard)
				message[0] -= static_cast<int>(position);
			return heard;
		};
		CHECK(play({0x90, 50, 100}) == Messages{{0, 0x90, 74}});
		CHECK(play({0xB0, 64, 127}) == Messages{{0, 0xB0, 64}});
		CHECK(play({0x80, 50, 0}) == Messages{{0, 0x80, 74}});
	}
}

TEST_CASE("the layers get the key switches of the source's articulation map past their key ranges", "[unit]")
{
	Stack stack({{50, 0.5, 0}, {70, 0.5, 0}}, 0);
	const ObjectId low = stack.addLayer({{"keyHigh", 59}, {"transpose", 5}});
	const ObjectId high = stack.addLayer({{"keyLow", 60}});
	const ObjectId none = stack.addLayer({{"keyLow", 100}});
	const ObjectId second = stack.addLayer({{"channels", {2}}});
	const Json map = {{"name", "Strings"},
		{"slots",
			{{{"name", "Arco"}, {"trigger", 36}, {"outputs", {{{"status", "note"}, {"data1", 24}, {"data2", 100}}}}},
				{{"name", "Pizzicato"}, {"trigger", 37},
					{"outputs", {{{"status", "note"}, {"data1", 25}, {"data2", 100}}}}}}}};
	const auto id = run(stack.client, "articulationMap.add", map).at("map").at("id").get<ObjectId>();
	run(stack.client, "track.set", {{"track", stack.source}, {"articulationMap", id}});
	const auto check = [&]
	{
		CHECK(played(stack, low, 2 * g_beat) ==
			Messages{{0, 0x90, 24}, {0, 0x90, 55}, {1, 0x80, 24}, {g_beat / 2, 0x80, 55}});
		CHECK(played(stack, high, 2 * g_beat).size() == 4);
		CHECK(played(stack, second, 2 * g_beat).empty());
	};
	check();
	CHECK(played(stack, none, 2 * g_beat).empty()); // it plays none of the notes that select the slot

	// Through an insert, too, which would change the key switch otherwise.
	run(stack.client, "channel.set",
		{{"channel", stack.channelOf(stack.source)},
			{"midiInserts", {{"slots", {{{"effect", "chordGenerator"}, {"parameters", {{"chord", "Power"}}}}}}}}});
	const Messages chord = played(stack, low, g_beat);
	REQUIRE(chord.size() >= 3);
	CHECK(chord[0] == std::array<int, 3>{0, 0x90, 24});
	CHECK(std::count_if(chord.begin(), chord.end(), [](const auto& each) { return each[1] == 0x90 && each[2] < 40; }) ==
		1);

	// A remote trigger played into the source switches its layers.
	run(stack.client, "transport.stop");
	run(stack.client, "midi.capture", {{"start", true}});
	const auto position = run(stack.client, "audio.get").at("position").get<uint64_t>();
	run(stack.client, "midi.inject",
		{{"channel", stack.channelOf(stack.source)},
			{"messages", {{{"position", position}, {"bytes", {0x90, 37, 100}}}}}});
	run(stack.client, "audio.render", {{"frames", 64}});
	const Json heard = run(stack.client, "midi.capture").at("captured");
	const auto at = static_cast<int>(position);
	for (const ObjectId layer : {low, high, none})
		CHECK(captured(heard, stack.channelOf(layer)) == Messages{{at, 0x90, 25}, {at, 0x80, 25}});
	CHECK(captured(heard, stack.channelOf(second)).empty());
}

TEST_CASE("a varied velocity passes a layer's filter and its own modifiers on every pass", "[unit]")
{
	Stack stack({{60, 0.5, 0}}, 0);
	const ObjectId plain = stack.addLayer();
	const ObjectId loud = stack.addLayer({{"velocityLow", 80}});
	const ObjectId shifted = stack.addLayer();
	run(stack.client, "channel.set",
		{{"channel", stack.channelOf(shifted)}, {"modifiers", {{"velocityShift", -10}, {"transpose", 1}}}});
	const Json notes = stack.project().at("midiParts").at(0).at("notes");
	run(stack.client, "note.set",
		{{"part", stack.part}, {"notes", {{{"id", notes.at(0).at("id")}, {"velocityVariance", 0.5}}}}});
	const std::vector<RenderNote> source = stack.notes(plain);
	const std::vector<RenderNote> through = stack.notes(loud);
	const std::vector<RenderNote> own = stack.notes(shifted);
	REQUIRE(source.size() == 1);
	REQUIRE(through.size() == 1);
	REQUIRE(own.size() == 1);
	CHECK(own[0].pitch == 61);
	int passed = 0;
	for (uint64_t pass = 0; pass < 64; ++pass)
	{
		uint16_t velocity = 0;
		uint16_t other = 0;
		REQUIRE(source[0].playsOn(pass, velocity));
		const int drawn = midi::velocityToMidi1(velocity);
		CHECK(through[0].playsOn(pass, other) == (drawn >= 80));
		passed += drawn >= 80 ? 1 : 0;
		REQUIRE(own[0].playsOn(pass, other));
		CHECK(midi::velocityToMidi1(other) == std::max(drawn - 10, 1));
	}
	CHECK(passed > 0);
	CHECK(passed < 64);
}

TEST_CASE("automation lanes of the source play its layers", "[unit]")
{
	Stack stack({{60, 0.5, 0}, {60, 0.5, 0}, {60, 0.5, 0}}, 0);
	const ObjectId first = stack.addLayer({{"channels", {1}}});
	const ObjectId second = stack.addLayer({{"channels", {2}}});
	const auto lane = [&stack](Json target, Json points)
	{
		const auto id =
			run(stack.client, "automationLane.add", {{"track", stack.source}, {"target", std::move(target)}})
				.at("lane")
				.at("id")
				.get<ObjectId>();
		run(stack.client, "automationPoint.add", {{"lane", id}, {"points", std::move(points)}});
	};
	const auto controls = [](const Messages& messages)
	{
		Messages result;
		std::copy_if(messages.begin(), messages.end(), std::back_inserter(result),
			[](const std::array<int, 3>& each) { return each[1] == 0xB0 && each[2] == 11; });
		return result;
	};
	const bool insert = GENERATE(false, true);
	INFO("with an insert " << insert);
	if (insert)
		run(stack.client, "channel.set", {{"channel", stack.channelOf(stack.source)}, {"midiInserts", octaves()}});
	SECTION("a controller, through the filter's MIDI channels")
	{
		lane({{"type", "controller"}, {"number", 11}, {"channel", 0}},
			{{{"position", 0}, {"value", 0.25}, {"shape", "step"}},
				{{"position", g_beatTicks}, {"value", 0.75}, {"shape", "step"}}});
		CHECK(controls(played(stack, first, 2 * g_beat)) == Messages{{0, 0xB0, 11}, {g_beat, 0xB0, 11}});
		CHECK(controls(played(stack, second, 2 * g_beat)).empty());
	}
	SECTION("the mute, which ends the notes that sound")
	{
		lane({{"type", "mute"}},
			{{{"position", 0}, {"value", 0.0}}, {{"position", g_beatTicks / 4}, {"value", 1.0}},
				{{"position", 2 * g_beatTicks}, {"value", 0.0}}});
		Messages notes = played(stack, first, 3 * g_beat);
		notes.erase(
			std::remove_if(notes.begin(), notes.end(), [](const auto& each) { return each[2] != 60; }), notes.end());
		CHECK(notes ==
			Messages{{0, 0x90, 60}, {g_beat / 4, 0x80, 60}, {2 * g_beat, 0x90, 60}, {(5 * g_beat) / 2, 0x80, 60}});
	}
	SECTION("the mute, which releases the pedals until it lets the notes play again")
	{
		lane({{"type", "mute"}},
			{{{"position", 0}, {"value", 0.0}}, {{"position", g_beatTicks / 4}, {"value", 1.0}},
				{{"position", 2 * g_beatTicks}, {"value", 0.0}}});
		run(stack.client, "controller.add",
			{{"part", stack.part},
				{"controllers",
					{{{"position", 0}, {"number", 64}, {"value", 1.0}},
						{{"position", 0}, {"number", 66}, {"value", 1.0}},
						{{"position", g_beatTicks / 2}, {"number", 66}, {"value", 0.0}},
						{{"position", g_beatTicks}, {"number", 69}, {"value", 1.0}},
						{{"position", (5 * g_beatTicks) / 2}, {"number", 64}, {"value", 0.0}}}}});
		// The pedals' messages as {position, controller, value}, from a position on.
		const auto pedals = [&](int64_t from)
		{
			run(stack.client, "transport.stop");
			run(stack.client, "transport.locate", {{"position", from * g_beat}});
			run(stack.client, "audio.render", {{"frames", 64}});
			const int start = run(stack.client, "audio.get").at("position").get<int>();
			run(stack.client, "midi.capture", {{"start", true}});
			run(stack.client, "transport.play");
			run(stack.client, "audio.render", {{"frames", (3 - from) * g_beat}});
			Messages result;
			const Json capture = run(stack.client, "midi.capture");
			for (const Json& message : capture.at("captured"))
				if (const auto bytes = message.at("bytes").get<std::vector<int>>();
					message.at("channel") == stack.channelOf(first) && bytes[0] == 0xB0)
					result.push_back({message.at("position").get<int>() - start, bytes.at(1), bytes.at(2)});
			std::sort(result.begin(), result.end());
			return result;
		};
		CHECK(pedals(0) ==
			Messages{{0, 64, 127}, {0, 66, 127}, {g_beat / 4, 64, 0}, {g_beat / 4, 66, 0}, {2 * g_beat, 64, 127},
				{2 * g_beat, 69, 127}, {(5 * g_beat) / 2, 64, 0}});
		// From within the mute, where the chase finds the sustain pedal down.
		const Messages within = pedals(1);
		CAPTURE(within);
		CHECK(std::none_of(
			within.begin(), within.end(), [](const auto& each) { return each[0] < g_beat && each[2] != 0; }));
		CHECK(std::count(within.begin(), within.end(), std::array<int, 3>{g_beat, 64, 127}) == 1);
		CHECK(std::count(within.begin(), within.end(), std::array<int, 3>{g_beat, 69, 127}) == 1);
	}
	SECTION("the mute, whose Read is switched on over a pedal that is down")
	{
		const Json sustain = {{{"position", 0}, {"number", 64}, {"value", 1.0}},
			{{"position", g_beatTicks}, {"number", 64}, {"value", 0.0}}};
		run(stack.client, "controller.add", {{"part", stack.part}, {"controllers", sustain}});
		lane({{"type", "mute"}},
			{{{"position", 0}, {"value", 0.0}}, {{"position", g_beatTicks / 2}, {"value", 1.0}},
				{{"position", 2 * g_beatTicks}, {"value", 0.0}}});
		const Json lanes = run(stack.client, "automationLane.list");
		const Json id = lanes.at("lanes").at(0).at("id");
		const auto read = [&](bool on) { run(stack.client, "automationLane.set", {{"lane", id}, {"read", on}}); };
		read(false);
		// The sustain pedal's messages as {position, value} while it plays, with Read switched at each position.
		const auto pedal = [&](int64_t from, const std::vector<std::pair<int64_t, bool>>& switches)
		{
			run(stack.client, "transport.stop");
			run(stack.client, "transport.locate", {{"position", from}});
			run(stack.client, "audio.render", {{"frames", 64}});
			const int64_t start = run(stack.client, "audio.get").at("position").get<int64_t>() - from;
			run(stack.client, "midi.capture", {{"start", true}});
			run(stack.client, "transport.play");
			int64_t at = from;
			for (const auto& [position, on] : switches)
			{
				run(stack.client, "audio.render", {{"frames", position - at}});
				read(on);
				at = position;
			}
			run(stack.client, "audio.render", {{"frames", (3 * g_beat) - at}});
			std::vector<std::pair<int64_t, int>> result;
			const Json capture = run(stack.client, "midi.capture");
			for (const Json& message : capture.at("captured"))
				if (const auto bytes = message.at("bytes").get<std::vector<int>>();
					message.at("channel") == stack.channelOf(first) && bytes[0] == 0xB0 && bytes[1] == 64)
					result.emplace_back(message.at("position").get<int64_t>() - start, bytes.at(2));
			read(false);
			return result;
		};
		using Pedal = std::vector<std::pair<int64_t, int>>;
		// Whole blocks of 64 samples.
		constexpr int64_t early = g_beat / 4 / 64 * 64;
		constexpr int64_t late = (3 * g_beat) / 4 / 64 * 64;
		if (!insert) // else the feeder plays all along
		{
			// Pressed by the chase, the pedal is known too.
			for (const int64_t from : {int64_t{0}, int64_t{64}})
			{
				INFO("from " << from);
				CHECK(pedal(from, {{early, true}}) == Pedal{{from, 127}, {g_beat / 2, 0}});
				CHECK(pedal(from, {{late, true}}) == Pedal{{from, 127}, {late, 0}});
				// Switched off and on again before the mute, the feeder that comes back knows it as well.
				CHECK(pedal(from, {{early, true}, {early + 640, false}, {early + 1280, true}}) ==
					Pedal{{from, 127}, {g_beat / 2, 0}});
			}
			// A stop lifts it, and without the chase nothing presses it again: the mute has none to release, nor to
			// press after it.
			run(stack.client, "settings.set", {{"key", "midi.chaseControllers"}, {"value", false}});
			run(stack.client, "transport.stop");
			run(stack.client, "transport.locate", {{"position", 0}});
			run(stack.client, "transport.play");
			run(stack.client, "audio.render", {{"frames", early}});
			CHECK(pedal(late, {{late + 64, true}}).empty());
			// A pedal of the layer's own part isn't the source's, whose mute leaves it alone.
			run(stack.client, "midiPart.remove", {{"part", stack.part}});
			const Json own =
				run(stack.client, "midiPart.add", {{"track", first}, {"position", 0}, {"length", 4 * g_beatTicks}});
			run(stack.client, "controller.add", {{"part", own.at("part").at("id")}, {"controllers", sustain}});
			CHECK(pedal(0, {{early, true}}) == Pedal{{0, 127}, {g_beat, 0}});
		}
		else
		{
			CHECK(pedal(0, {{early, true}}) == Pedal{{0, 127}, {g_beat / 2, 0}});
			CHECK(pedal(0, {{late, true}}) == Pedal{{0, 127}, {late, 0}});
		}
	}
	SECTION("poly pressure, which moves with the layer's transposition, and pitch bend")
	{
		const ObjectId octave = stack.addLayer({{"channels", {1}}, {"transpose", 12}});
		const ObjectId beyond = stack.addLayer({{"channels", {1}}, {"transpose", 100}});
		const Json points = {{{"position", 0}, {"value", 0.25}, {"shape", "step"}},
			{{"position", g_beatTicks}, {"value", 0.75}, {"shape", "step"}}};
		lane({{"type", "polyPressure"}, {"number", 60}, {"channel", 0}}, points);
		lane({{"type", "pitchBend"}, {"channel", 0}}, points);
		const auto of = [&](ObjectId layer, int status)
		{
			Messages result;
			for (const std::array<int, 3>& each : played(stack, layer, 2 * g_beat))
				if (each[1] == status)
					result.push_back({each[0], each[1], status == 0xA0 ? each[2] : 0});
			return result;
		};
		CHECK(of(first, 0xA0) == Messages{{0, 0xA0, 60}, {g_beat, 0xA0, 60}});
		CHECK(of(octave, 0xA0) == Messages{{0, 0xA0, 72}, {g_beat, 0xA0, 72}});
		CHECK(of(beyond, 0xA0).empty());
		CHECK(of(second, 0xA0).empty());
		for (const ObjectId layer : {first, octave, beyond})
			CHECK(of(layer, 0xE0) == Messages{{0, 0xE0, 0}, {g_beat, 0xE0, 0}});
		CHECK(of(second, 0xE0).empty());
	}
	if (insert)
	{
		SECTION("a parameter of an insert")
		{
			// The chord, from the octave to the fifth of the power chord on beat 2.
			lane({{"type", "midiEffect"}, {"number", 0}, {"parameter", 0}},
				{{{"position", 0}, {"value", 10.0}, {"shape", "step"}},
					{{"position", g_beatTicks}, {"value", 9.0}, {"shape", "step"}}});
			std::vector<int> pitches;
			for (const std::array<int, 3>& each : played(stack, first, 2 * g_beat))
				if (each[1] == 0x90)
					pitches.push_back(each[2]);
			REQUIRE(pitches.size() >= 4);
			CHECK(pitches[0] == 60);
			CHECK(pitches[1] == 72);
			CHECK(pitches[2] == 60);
			CHECK(pitches[3] == 67);
			// automation.values lists it on the source only: the layer's channel has no such slot.
			bool listed = false;
			const Json values = run(stack.client, "automation.values");
			for (const Json& item : values.at("channels"))
			{
				const bool ofSource = item.value("channel", ObjectId{0}) == stack.channelOf(stack.source);
				listed = listed || (ofSource && item.at("shown").contains("midiInserts"));
				CHECK_FALSE(item.at("shown").contains("midiSends"));
				for (const Json& value : item.at("values"))
					CHECK((ofSource || value.at("target").at("type") != "midiEffect"));
			}
			CHECK(listed);
		}
	}
}

TEST_CASE("layers fed through the source's inserts render bit-identically for any number of threads", "[integration]")
{
	const auto render = [](int threads)
	{
		Stack stack({{48, 0.5, 0}, {55, 0.8, 0}, {60, 0.5, 0}}, 0);
		for (const Json& filter : {Json{{"keyHigh", 59}}, Json{{"keyLow", 60}}, Json{{"transpose", 7}}})
		{
			const ObjectId layer = stack.addLayer(filter);
			run(stack.client, "layered.replaceLayer",
				{{"folder", stack.folder}, {"track", layer}, {"instrument", "testSynth"}});
			run(stack.client, "channel.set",
				{{"channel", stack.channelOf(layer)}, {"modifiers", {{"velocityShift", 5}}}});
		}
		Json inserts = octaves();
		inserts["slots"].push_back({{"effect", "arpeggiator"}});
		run(stack.client, "channel.set", {{"channel", stack.channelOf(stack.source)}, {"midiInserts", inserts}});
		run(stack.client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
		run(stack.client, "transport.play");
		run(stack.client, "audio.render", {{"frames", 40000}});
		return run(stack.client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 40000}})
			.at("samples")
			.get<std::vector<float>>();
	};
	const std::vector<float> one = render(1);
	CHECK(std::any_of(one.begin(), one.end(), [](float sample) { return std::abs(sample) > 0.01F; }));
	CHECK(render(2) == one);
	CHECK(render(8) == one);
}

namespace
{
	// An articulation map whose one slot sends the key switch 24.
	void addKeySwitches(Stack& stack)
	{
		const Json map = {{"name", "Strings"},
			{"slots",
				{{{"name", "Arco"}, {"trigger", 36},
					{"outputs", {{{"status", "note"}, {"data1", 24}, {"data2", 100}}}}}}}};
		const Json id = run(stack.client, "articulationMap.add", map).at("map").at("id");
		run(stack.client, "track.set", {{"track", stack.source}, {"articulationMap", id}});
	}

	ObjectId addLane(Stack& stack, ObjectId track, Json target, Json points)
	{
		const auto id = run(stack.client, "automationLane.add", {{"track", track}, {"target", std::move(target)}})
							.at("lane")
							.at("id")
							.get<ObjectId>();
		run(stack.client, "automationPoint.add", {{"lane", id}, {"points", std::move(points)}});
		return id;
	}

	// What the project has of a kind on a track.
	std::vector<Json> listed(Stack& stack, const std::string& kind, ObjectId track)
	{
		std::vector<Json> result;
		const Json project = stack.project();
		for (const Json& each : project.at(kind))
			if (each.at("track") == track)
				result.push_back(each);
		return result;
	}

	// The messages {position, status, data 1, data 2} that a layer's instrument gets from a position on, with do's
	// commands at the positions they are listed with.
	using Actions = std::vector<std::pair<int64_t, std::function<void()>>>;
	std::vector<std::array<int, 4>> playedWith(Stack& stack, ObjectId layer, int64_t frames, const Actions& actions)
	{
		run(stack.client, "transport.stop");
		run(stack.client, "transport.locate", {{"position", 0}});
		run(stack.client, "audio.render", {{"frames", 64}});
		const int start = run(stack.client, "audio.get").at("position").get<int>();
		run(stack.client, "midi.capture", {{"start", true}});
		run(stack.client, "transport.play");
		int64_t at = 0;
		for (const auto& [position, act] : actions)
		{
			run(stack.client, "audio.render", {{"frames", position - at}});
			act();
			at = position;
		}
		run(stack.client, "audio.render", {{"frames", frames - at}});
		std::vector<std::array<int, 4>> result;
		const Json capture = run(stack.client, "midi.capture");
		for (const Json& message : capture.at("captured"))
			if (const auto bytes = message.at("bytes").get<std::vector<int>>();
				message.at("channel") == stack.channelOf(layer))
				result.push_back({message.at("position").get<int>() - start, bytes.at(0), bytes.at(1),
					bytes.size() > 2 ? bytes.at(2) : 0});
		return result;
	}

	using Full = std::vector<std::array<int, 4>>;

	// Those of one status and first data byte, without them.
	std::vector<std::pair<int64_t, int>> valuesOf(const Full& messages, int status, int data)
	{
		std::vector<std::pair<int64_t, int>> result;
		for (const std::array<int, 4>& each : messages)
			if (each[1] == status && each[2] == data)
				result.emplace_back(each[0], each[3]);
		return result;
	}

	using Values = std::vector<std::pair<int64_t, int>>;
}

TEST_CASE("layered.split gives the layers the source's inserts, articulation map and lanes, and they play on", "[unit]")
{
	Stack stack({{50, 0.5, 0}, {57, 0.5, 0}}, 0);
	const ObjectId all = stack.addLayer();
	const ObjectId octave = stack.addLayer({{"transpose", 12}});
	const ObjectId sourceChannel = stack.channelOf(stack.source);
	addKeySwitches(stack);
	// Two slots above the divider play the source's input alone; the second insert below it is off.
	run(stack.client, "channel.set",
		{{"channel", sourceChannel},
			{"midiInserts",
				{{"divider", 1},
					{"slots",
						{{{"effect", "arpeggiator"}},
							{{"effect", "chordGenerator"}, {"parameters", {{"chord", "Octave"}}}}}}}}});
	addLane(stack, stack.source, {{"type", "controller"}, {"number", 11}, {"channel", 0}},
		{{{"position", 0}, {"value", 0.25}, {"shape", "step"}},
			{{"position", g_beatTicks}, {"value", 0.75}, {"shape", "step"}}});
	// The chord, from the octave to the fifth of the power chord on beat 2.
	addLane(stack, stack.source, {{"type", "midiEffect"}, {"number", 1}, {"parameter", 0}},
		{{{"position", 0}, {"value", 10.0}, {"shape", "step"}},
			{{"position", g_beatTicks}, {"value", 9.0}, {"shape", "step"}}});
	// The layer has an insert of its own, which a lane of its own moves: it comes after the source's.
	const auto own = [&] { return listed(stack, "automation", octave); };
	run(stack.client, "channel.set",
		{{"channel", stack.channelOf(octave)},
			{"midiInserts", {{"slots", {{{"effect", "chordGenerator"}, {"parameters", {{"chord", "Octave"}}}}}}}}});
	addLane(stack, octave, {{"type", "midiEffect"}, {"number", 0}, {"parameter", 0}},
		{{{"position", 0}, {"value", 10.0}, {"shape", "step"}}});

	// Quick controls of that insert: the track's own, and the other layer's.
	const auto quickControl = [&](ObjectId track, size_t slot)
	{ return run(stack.client, "quickControl.list", {{"track", track}}).at("quickControls").at(slot).at("target"); };
	const Json chord = {{"type", "midiEffect"}, {"number", 0}, {"parameter", 0}};
	run(stack.client, "quickControl.assign", {{"track", octave}, {"slot", 2}, {"target", chord}});
	Json others = chord;
	others["track"] = octave;
	run(stack.client, "quickControl.assign", {{"track", all}, {"slot", 1}, {"target", others}});

	const auto play = [&](ObjectId layer) { return playedWith(stack, layer, 2 * g_beat, {}); };
	const Full allBefore = play(all);
	const Full octaveBefore = play(octave);
	CHECK(valuesOf(allBefore, 0x90, 24).size() == 1); // the key switch, which no insert changes
	CHECK(valuesOf(allBefore, 0x90, 62).size() == 1);
	CHECK(valuesOf(allBefore, 0x90, 64).size() == 1);
	CHECK(valuesOf(allBefore, 0xB0, 11).size() == 2);
	CHECK(octaveBefore.size() > allBefore.size());
	const Json document = stack.project();

	const Json split = run(stack.client, "layered.split", {{"folder", stack.folder}});
	CHECK(split.at("leftOut").empty());
	CHECK(play(all) == allBefore);
	CHECK(play(octave) == octaveBefore);
	REQUIRE(own().size() == 3);
	CHECK(own().at(0).at("target").at("number") == 1); // its own effect moved behind the source's
	CHECK(quickControl(octave, 2).at("number") == 1);
	CHECK(quickControl(all, 1).at("number") == 1);
	CHECK(quickControl(all, 1).at("track") == octave);

	run(stack.client, "history.undo");
	CHECK(quickControl(octave, 2).at("number") == 0);
	CHECK(quickControl(all, 1).at("number") == 0);
	CHECK(stack.project().at("channels") == document.at("channels"));
	CHECK(stack.project().at("automation") == document.at("automation"));
	CHECK(play(all) == allBefore);
	CHECK(play(octave) == octaveBefore);
	run(stack.client, "history.redo");
	CHECK(play(octave) == octaveBefore);
}

TEST_CASE("layered.split names what doesn't fit a layer's track", "[unit]")
{
	Stack stack({{50, 0.5, 0}}, 0);
	const ObjectId full = stack.addLayer({{"keyHigh", 59}});
	const ObjectId open = stack.addLayer(); // it has room for everything
	run(stack.client, "channel.set", {{"channel", stack.channelOf(full)}, {"mute", true}});
	addLane(stack, stack.source, {{"type", "mute"}}, {{{"position", 0}, {"value", 0.0}}});
	addKeySwitches(stack);
	const Json octave = {{"effect", "chordGenerator"}, {"parameters", {{"chord", "Octave"}}}};
	const Json off = {{"effect", "chordGenerator"}, {"on", false}};
	run(stack.client, "channel.set",
		{{"channel", stack.channelOf(stack.source)},
			{"midiInserts", {{"slots", {off, octave, {{"effect", "arpeggiator"}}}}}}});
	run(stack.client, "channel.set",
		{{"channel", stack.channelOf(full)},
			{"midiInserts", {{"slots", {octave, Json::object(), octave, octave}}, {"divider", 1}}}});
	const Json points = {{{"position", 0}, {"value", 0.25}, {"shape", "step"}}};
	const Json expression = {{"type", "controller"}, {"number", 11}, {"channel", 0}};
	addLane(stack, stack.source, expression, points);
	addLane(stack, stack.source, {{"type", "controller"}, {"number", 1}, {"channel", 0}}, points);
	const ObjectId own = addLane(stack, full, expression, points);
	const Json map = run(stack.client, "articulationMap.add", {{"name", "Own"}}).at("map").at("id");
	run(stack.client, "track.set", {{"track", full}, {"articulationMap", map}});

	const Json split = run(stack.client, "layered.split", {{"folder", stack.folder}});
	std::string all;
	for (const Json& each : split.at("leftOut"))
	{
		CHECK(each.at("track") == full);
		all += each.at("what").get<std::string>() + "\n";
	}
	CAPTURE(all);
	CHECK(split.at("leftOut").size() == 6);
	CHECK_THAT(all, ContainsSubstring("mute button"));
	CHECK_THAT(all, ContainsSubstring("insert chordGenerator, which is off"));
	const std::vector<Json> given = listed(stack, "automation", open);
	CHECK(given.size() == 3);
	CHECK(given.at(0).at("target").at("type") == "mute");
	CHECK_THAT(all, ContainsSubstring("insert arpeggiator"));
	CHECK_THAT(all, ContainsSubstring("articulation map"));
	CHECK_THAT(all, ContainsSubstring("lane"));
	CHECK_THAT(all, ContainsSubstring("filter"));
	// One slot was free: it has the first insert that plays, before the layer's own two.
	const Json project = stack.project();
	for (const Json& channel : project.at("channels"))
		if (channel.at("track") == full)
		{
			const Json& slots = channel.at("midiInserts").at("slots");
			CHECK(channel.at("midiInserts").at("divider") == 1);
			CHECK(std::all_of(slots.begin(), slots.end(),
				[](const Json& slot) { return slot.at("effect") == "chordGenerator" && slot.at("on") == true; }));
		}
	for (const Json& track : project.at("tracks"))
		if (track.at("id") == full)
			CHECK(track.at("articulationMap") == map);
	const std::vector<Json> lanes = listed(stack, "automation", full);
	REQUIRE(lanes.size() == 2);
	CHECK(lanes.at(0).at("id") == own);
	CHECK(lanes.at(1).at("target").at("number") == 1);
}

TEST_CASE("layered.split names the settings that make a layer's track play something else", "[unit]")
{
	Stack stack({{50, 0.5, 0}}, 1);
	const ObjectId layer = stack.layers.at(0);
	const auto set = [&](ObjectId track, const std::string& key, Json value)
	{ run(stack.client, "channel.set", {{"channel", stack.channelOf(track)}, {key, std::move(value)}}); };
	const auto leftOut = [&]
	{
		std::vector<std::string> result;
		const Json split = run(stack.client, "layered.split", {{"folder", stack.folder}});
		for (const Json& each : split.at("leftOut"))
			result.push_back(each.at("what").get<std::string>());
		return result;
	};
	std::string named;
	SECTION("nothing, with modifiers of the layer's own and an insert that is off")
	{
		set(layer, "modifiers", {{"transpose", 3}});
		set(stack.source, "midiInserts", {{"slots", {{{"effect", "chordGenerator"}, {"on", false}}}}});
		CHECK(leftOut().empty());
		return;
	}
	SECTION("the layer's modifiers, which come before the inserts")
	{
		set(layer, "modifiers", {{"transpose", 3}});
		set(stack.source, "midiInserts", octaves());
		named = "the track's MIDI modifiers";
	}
	SECTION("the source's modifiers")
	{
		set(stack.source, "modifiers", {{"transpose", 3}});
		named = "the source's MIDI modifiers";
	}
	SECTION("the source's drum map")
	{
		const Json map = run(stack.client, "drumMap.add", {{"name", "Kit"}}).at("map").at("id");
		run(stack.client, "track.set", {{"track", stack.source}, {"drumMap", map}});
		named = "drum map";
	}
	SECTION("the source's chord following")
	{
		run(stack.client, "track.add", {{"type", "chord"}});
		run(stack.client, "chord.follow",
			{{"track", stack.source}, {"mode", "chords"}, {"sync", "known"}, {"chord", "C"}});
		named = "chord track";
	}
	SECTION("the source's mute button")
	{
		set(stack.source, "mute", true);
		named = "mute button";
	}
	SECTION("the source's disabled track")
	{
		run(stack.client, "track.set", {{"track", stack.source}, {"enabled", false}});
		named = "disabled track";
	}
	const std::vector<std::string> all = leftOut();
	REQUIRE(all.size() == 1);
	CHECK_THAT(all.at(0), ContainsSubstring(named));
}

TEST_CASE("layered.split joins racks that are bypassed or whose divider is in the way", "[unit]")
{
	Stack stack({{50, 0.5, 0}}, 1);
	const ObjectId layer = stack.layers.at(0);
	const Json octave = {{"effect", "chordGenerator"}, {"parameters", {{"chord", "Octave"}}}};
	const Json fifth = {{"effect", "chordGenerator"}, {"parameters", {{"chord", "Power"}}}};
	const auto set = [&](ObjectId track, const Json& rack)
	{ run(stack.client, "channel.set", {{"channel", stack.channelOf(track)}, {"midiInserts", rack}}); };
	const auto play = [&] { return playedWith(stack, layer, g_beat, {}); };
	// Splits, checks that the layer plays on as before, and gives its inserts.
	const auto split = [&]
	{
		const Full before = play();
		CHECK(run(stack.client, "layered.split", {{"folder", stack.folder}}).at("leftOut").empty());
		CHECK(play() == before);
		const Json project = stack.project();
		for (const Json& channel : project.at("channels"))
			if (channel.at("track") == layer)
				return channel.at("midiInserts");
		return Json();
	};
	const auto on = [](const Json& rack)
	{
		std::vector<bool> result;
		for (const Json& slot : rack.at("slots"))
			if (!slot.at("effect").get<std::string>().empty())
				result.push_back(slot.at("on").get<bool>());
		return result;
	};
	SECTION("the layer's rack is bypassed: its own inserts are off")
	{
		set(stack.source, {{"slots", {octave}}});
		set(layer, {{"bypass", true}, {"slots", {fifth}}});
		const Json rack = split();
		CHECK(rack.at("bypass") == false);
		CHECK(on(rack) == std::vector<bool>{true, false});
	}
	SECTION("the source's rack is bypassed: its inserts are off")
	{
		set(stack.source, {{"bypass", true}, {"slots", {octave}}});
		set(layer, {{"slots", {fifth}}});
		const Json rack = split();
		CHECK(rack.at("bypass") == false);
		CHECK(on(rack) == std::vector<bool>{false, true});
	}
	SECTION("the layer's divider moves up over empty slots to make room")
	{
		set(stack.source, {{"slots", {octave, fifth}}});
		set(layer, {{"divider", 3}, {"slots", {fifth, Json::object(), Json::object(), octave}}});
		const Json rack = split();
		CHECK(rack.at("divider") == 1);
		CHECK(on(rack) == std::vector<bool>{true, true, true, true});
	}
}

TEST_CASE("layered.split moves poly pressure with the notes it presses", "[unit]")
{
	Stack stack({{50, 0.5, 0}, {120, 0.5, 0}}, 0);
	const ObjectId layer = stack.addLayer({{"transpose", 12}});
	run(stack.client, "controller.add",
		{{"part", stack.part},
			{"controllers",
				{{{"type", "polyPressure"}, {"position", g_beatTicks / 4}, {"number", 50}, {"value", 0.5}},
					{{"type", "polyPressure"}, {"position", (5 * g_beatTicks) / 4}, {"number", 120},
						{"value", 0.5}}}}});
	const Full before = playedWith(stack, layer, 2 * g_beat, {});
	CHECK(valuesOf(before, 0xA0, 62).size() == 1);
	run(stack.client, "layered.split", {{"folder", stack.folder}});
	CHECK(playedWith(stack, layer, 2 * g_beat, {}) == before);
	const std::vector<Json> parts = listed(stack, "midiParts", layer);
	REQUIRE(parts.size() == 1);
	REQUIRE(parts.at(0).at("controllers").size() == 1); // key 132 is none
	CHECK(parts.at(0).at("controllers").at(0).at("number") == 62);
}

TEST_CASE("a pedal that the source's lane holds goes up where its mute lane mutes", "[unit]")
{
	Stack stack({{60, 0.5, 0}}, 1);
	const ObjectId layer = stack.layers.at(0);
	addLane(stack, stack.source, {{"type", "controller"}, {"number", 64}, {"channel", 0}},
		{{{"position", 0}, {"value", 1.0}, {"shape", "step"}}, {{"position", 3 * g_beatTicks}, {"value", 0.0}}});
	const auto pedal = [&](const Actions& actions)
	{ return valuesOf(playedWith(stack, layer, 4 * g_beat, actions), 0xB0, 64); };
	CHECK(pedal({}) == Values{{0, 127}, {3 * g_beat, 0}});
	SECTION("the mute lane")
	{
		addLane(stack, stack.source, {{"type", "mute"}},
			{{{"position", 0}, {"value", 0.0}}, {{"position", g_beatTicks / 2}, {"value", 1.0}},
				{{"position", 2 * g_beatTicks}, {"value", 0.0}}});
		CHECK(pedal({}) == Values{{0, 127}, {g_beat / 2, 0}, {2 * g_beat, 127}, {3 * g_beat, 0}});
	}
	SECTION("a mute lane that ends after the pedal went up")
	{
		addLane(stack, stack.source, {{"type", "mute"}},
			{{{"position", 0}, {"value", 0.0}}, {{"position", g_beatTicks / 2}, {"value", 1.0}},
				{{"position", (7 * g_beatTicks) / 2}, {"value", 0.0}}});
		const Values values = pedal({});
		REQUIRE(values.size() >= 2);
		CHECK(values.at(0) == std::pair<int64_t, int>{0, 127});
		CHECK(std::all_of(values.begin() + 1, values.end(),
			[](const auto& each) { return each.first >= g_beat / 2 && each.second == 0; }));
	}
	SECTION("the mute button")
	{
		const auto mute = [&](bool on)
		{ run(stack.client, "channel.set", {{"channel", stack.channelOf(stack.source)}, {"mute", on}}); };
		constexpr int64_t on = g_beat / 64 * 64;
		CHECK(pedal({{on, [&] { mute(true); }}, {2 * on, [&] { mute(false); }}}) ==
			Values{{0, 127}, {on, 0}, {2 * on, 127}, {3 * g_beat, 0}});
	}
	SECTION("the mute button, or the disabled track, on a layer whose own part plays the pedal")
	{
		const auto addPedal = [&](int64_t down, int64_t up)
		{
			const Json part = run(stack.client, "midiPart.add",
				{{"track", layer}, {"position", down * g_beatTicks}, {"length", 3 * g_beatTicks}});
			run(stack.client, "controller.add",
				{{"part", part.at("part").at("id")},
					{"controllers",
						{{{"position", 0}, {"number", 64}, {"value", 1.0}},
							{{"position", (up - down) * g_beatTicks}, {"number", 64}, {"value", 0.0}}}}});
		};
		const bool disable = GENERATE(false, true);
		INFO("disabled " << disable);
		const auto silence = [&]
		{
			if (disable)
				run(stack.client, "track.set", {{"track", stack.source}, {"enabled", false}});
			else
				run(stack.client, "channel.set", {{"channel", stack.channelOf(stack.source)}, {"mute", true}});
		};
		constexpr int64_t at = g_beat / 64 * 64;
		addPedal(6, 7);
		const auto play = [&] { return valuesOf(playedWith(stack, layer, 8 * g_beat, {{at, silence}}), 0xB0, 64); };
		SECTION("later")
		{
			if (GENERATE(false, true)) // the source's parts play through a feed then
				run(stack.client, "channel.set",
					{{"channel", stack.channelOf(stack.source)}, {"midiInserts", octaves()}});
			CHECK(play() == Values{{0, 127}, {at, 0}, {6 * g_beat, 127}, {7 * g_beat, 0}});
		}
		SECTION("and holds it there: it goes down again")
		{
			addPedal(0, 2);
			const Values values = play();
			CAPTURE(Json(values).dump());
			CHECK(values == Values{{0, 127}, {at, 0}, {at, 127}, {2 * g_beat, 0}, {6 * g_beat, 127}, {7 * g_beat, 0}});
		}
	}
	SECTION("a lane of the layer's own, which plays on")
	{
		addLane(stack, layer, {{"type", "controller"}, {"number", 64}, {"channel", 0}},
			{{{"position", 0}, {"value", 1.0}, {"shape", "step"}}, {{"position", 2 * g_beatTicks}, {"value", 0.0}}});
		const Actions mute = {{g_beat / 64 * 64,
			[&] { run(stack.client, "channel.set", {{"channel", stack.channelOf(stack.source)}, {"mute", true}}); }}};
		const Values values = pedal(mute);
		CHECK(std::none_of(values.begin(), values.end(),
			[](const auto& each) { return each.first < 2 * g_beat && each.second == 0; }));
	}
}

TEST_CASE("muting the source ends the notes and pedals that its parts hold on the layers", "[unit]")
{
	Stack stack({}, 1);
	const ObjectId layer = stack.layers.at(0);
	run(stack.client, "note.add",
		{{"part", stack.part},
			{"notes", {{{"position", 0}, {"length", 4 * g_beatTicks}, {"pitch", 60}, {"velocity", 0.5}}}}});
	run(stack.client, "controller.add",
		{{"part", stack.part}, {"controllers", {{{"position", 0}, {"number", 64}, {"value", 1.0}}}}});
	// A note of the layer's own part, which plays on.
	const Json own =
		run(stack.client, "midiPart.add", {{"track", layer}, {"position", 0}, {"length", 8 * g_beatTicks}});
	run(stack.client, "note.add",
		{{"part", own.at("part").at("id")},
			{"notes", {{{"position", 0}, {"length", 4 * g_beatTicks}, {"pitch", 40}, {"velocity", 0.5}}}}});
	const bool insert = GENERATE(false, true);
	INFO("with an insert " << insert);
	if (insert)
		run(stack.client, "channel.set", {{"channel", stack.channelOf(stack.source)}, {"midiInserts", octaves()}});
	constexpr int64_t at = g_beat / 64 * 64;
	// The note's start, then where it ends.
	const auto ends = [](const Full& messages, int pitch)
	{
		std::vector<int> result;
		for (const std::array<int, 4>& each : messages)
			if (each[2] == pitch && (each[1] == 0x80 || (each[1] == 0x90 && each[3] == 0)))
				result.push_back(each[0]);
		return result;
	};
	SECTION("the mute button, and the pedal goes down again as it is let go")
	{
		const auto mute = [&](bool on)
		{ run(stack.client, "channel.set", {{"channel", stack.channelOf(stack.source)}, {"mute", on}}); };
		const Full messages =
			playedWith(stack, layer, 5 * g_beat, {{at, [&] { mute(true); }}, {2 * at, [&] { mute(false); }}});
		CHECK(ends(messages, 60) == std::vector<int>{at});
		CHECK(ends(messages, 40) == std::vector<int>{4 * g_beat});
		CHECK(valuesOf(messages, 0xB0, 64) == Values{{0, 127}, {at, 0}, {2 * at, 127}});
	}
	SECTION("a disabled source")
	{
		const Full messages = playedWith(stack, layer, 2 * g_beat,
			{{at, [&] { run(stack.client, "track.set", {{"track", stack.source}, {"enabled", false}}); }}});
		CHECK(ends(messages, 60) == std::vector<int>{at});
		CHECK(ends(messages, 40).empty());
		CHECK(valuesOf(messages, 0xB0, 64) == Values{{0, 127}, {at, 0}});
	}
	SECTION("a mute lane whose Read is switched on during the note")
	{
		const ObjectId lane = addLane(stack, stack.source, {{"type", "mute"}},
			{{{"position", 0}, {"value", 0.0}}, {{"position", 2 * g_beatTicks}, {"value", 1.0}},
				{{"position", 3 * g_beatTicks}, {"value", 0.0}}});
		const auto read = [&](bool on) { run(stack.client, "automationLane.set", {{"lane", lane}, {"read", on}}); };
		read(false);
		const Full messages = playedWith(stack, layer, 5 * g_beat, {{at, [&] { read(true); }}});
		CHECK(ends(messages, 60) == std::vector<int>{2 * g_beat});
		CHECK(ends(messages, 40) == std::vector<int>{4 * g_beat});
		CHECK(valuesOf(messages, 0xB0, 64) == Values{{0, 127}, {2 * g_beat, 0}, {3 * g_beat, 127}});
	}
}
