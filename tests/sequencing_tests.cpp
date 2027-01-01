// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/transportjumps.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::ticks;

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
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	ObjectId idOf(const Json& result, const char* kind)
	{
		return result.at(kind).at("id").get<ObjectId>();
	}

	ObjectId channelOf(Client& client, ObjectId track)
	{
		const Json project = run(client, "project.get");
		ObjectId channel = 0;
		for (const Json& t : project.at("tracks"))
			if (t.at("id").get<ObjectId>() == track)
				channel = t.at("channel").get<ObjectId>();
		REQUIRE(channel != 0);
		return channel;
	}

	struct TestNote
	{
		int64_t start = 0; // project samples
		int64_t end = 0;
		int pitch = 60;
	};

	// An instrument track playing the note probe, with a MIDI track routed to it; each has a MIDI part from 0.
	class Song
	{
	public:
		explicit Song(int blockSize, const std::filesystem::path& settings = {})
			: engine(gnubase::audio::makeBackends(), settings)
		{
			run(client, "audio.setDevice", {{"blockSize", blockSize}, {"inputChannels", 0}, {"captureSeconds", 1}});
			instrument = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
			midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
			run(client, "channel.set", {{"channel", channelOf(client, instrument)}, {"instrument", "noteProbe"}});
			run(client, "channel.set",
				{{"channel", channelOf(client, midi)}, {"output", channelOf(client, instrument)}});
			for (const ObjectId track : {instrument, midi})
				m_parts.push_back(
					idOf(run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", ticks(48000)}}),
						"part"));
		}

		// Adds another MIDI track routed to the instrument track, with a part from 0; returns the part's index for
		// add and the track's id.
		std::pair<int, ObjectId> addMidiTrack()
		{
			const ObjectId track = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
			run(client, "channel.set",
				{{"channel", channelOf(client, track)}, {"output", channelOf(client, instrument)}});
			m_parts.push_back(idOf(
				run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", ticks(48000)}}), "part"));
			return {static_cast<int>(m_parts.size()) - 1, track};
		}

		// Adds a note to the instrument track's part (0), the MIDI track's (1) or another MIDI track's, with the
		// articulations of its track's articulation map (#175).
		void add(int part, const TestNote& note, const Json& articulations = Json::array())
		{
			run(client, "note.add",
				{{"part", m_parts[static_cast<size_t>(part)]},
					{"notes",
						{{{"position", ticks(note.start)}, {"length", ticks(note.end - note.start)},
							{"pitch", note.pitch}, {"velocity", 0.8}, {"articulations", articulations}}}}});
			notes.push_back(note);
		}

		// Adds controller events, as controller.add takes them, to a part as add does.
		void addControllers(int part, const Json& controllers)
		{
			run(client, "controller.add", {{"part", m_parts[static_cast<size_t>(part)]}, {"controllers", controllers}});
		}

		std::vector<float> capture(int channel, int64_t frames)
		{
			return run(client, "audio.capture", {{"channel", channel}, {"start", 0}, {"frames", frames}})
				.at("samples")
				.get<std::vector<float>>();
		}

		// Checks the probe's output against the notes that should sound at the positions played, -1 when stopped.
		// A jump chases the notes that sound where it lands, or, without chasing, only plays those that start from
		// there on.
		void check(const std::vector<int64_t>& played, bool chase = true)
		{
			const std::vector<float> count = capture(0, static_cast<int64_t>(played.size()));
			const std::vector<float> pitches = capture(1, static_cast<int64_t>(played.size()));
			std::set<const TestNote*> sounding;
			size_t wrong = 0;
			size_t first = 0;
			for (size_t i = 0; i < played.size(); ++i)
			{
				const int64_t position = played[i];
				if (position < 0 || i == 0 || played[i - 1] + 1 != position)
				{
					sounding.clear();
					for (const TestNote& note : notes)
						if (chase && position >= 0 && note.start < position && note.end > position)
							sounding.insert(&note);
				}
				for (auto note = sounding.begin(); note != sounding.end();)
					note = (*note)->end <= position ? sounding.erase(note) : std::next(note);
				for (const TestNote& note : notes)
					if (note.start == position)
						sounding.insert(&note);
				float sum = 0.0f;
				for (const TestNote* note : sounding)
					sum += static_cast<float>(note->pitch);
				if ((count[i] != static_cast<float>(sounding.size()) || pitches[i] != sum) && wrong++ == 0)
					first = i;
			}
			INFO(wrong << " wrong frames, the first at frame " << first << " (position " << played[first] << ")");
			CHECK(wrong == 0);
		}

		Engine engine;
		Client client{engine};
		ObjectId instrument = 0;
		ObjectId midi = 0;
		std::vector<TestNote> notes;

		ObjectId part(int index) const { return m_parts[static_cast<size_t>(index)]; }

	private:
		std::vector<ObjectId> m_parts;
	};

	// A MIDI 1.0 message an instrument played, at its frame on the audio device.
	struct Played
	{
		int64_t position = 0;
		std::vector<int> bytes;

		bool operator==(const Played& other) const { return position == other.position && bytes == other.bytes; }
	};

	std::ostream& operator<<(std::ostream& out, const Played& played)
	{
		out << played.position << ":";
		for (const int byte : played.bytes)
			out << " " << byte;
		return out;
	}

	// What the instruments played since the last call; pitch bends without their value.
	std::vector<Played> captured(Client& client)
	{
		const Json capture = run(client, "midi.capture");
		CHECK(capture.at("dropped") == 0);
		std::vector<Played> messages;
		for (const Json& message : capture.at("captured"))
		{
			Played played{message.at("position").get<int64_t>(), message.at("bytes").get<std::vector<int>>()};
			if ((played.bytes.at(0) & 0xF0) == 0xE0)
				played.bytes.resize(1);
			messages.push_back(played);
		}
		return messages;
	}

	// What the instruments got since the last call, as captured() returns it but with pitch bends' values.
	std::vector<Played> capturedMessages(Client& client)
	{
		const Json capture = run(client, "midi.capture");
		CHECK(capture.at("dropped") == 0);
		std::vector<Played> messages;
		for (const Json& message : capture.at("captured"))
			messages.push_back({message.at("position").get<int64_t>(), message.at("bytes").get<std::vector<int>>()});
		return messages;
	}

	using ControllerBytes = std::vector<std::vector<int>>;

	// The controller, program, channel pressure and pitch bend messages the instrument got in the next 64 frames,
	// sorted, so that one sent twice shows, or in the order it got them.
	ControllerBytes controllersPlayed(Client& client, bool sorted = true)
	{
		run(client, "audio.render", {{"frames", 64}});
		ControllerBytes bytes;
		const Json capture = run(client, "midi.capture");
		for (const Json& captured : capture.at("captured"))
			if (const auto message = captured.at("bytes").get<std::vector<int>>(); message[0] >= 0xB0)
				bytes.push_back(message);
		if (sorted)
			std::sort(bytes.begin(), bytes.end());
		return bytes;
	}

	std::vector<int64_t> positions(int64_t start, int64_t frames, int64_t left = 0, int64_t right = 0)
	{
		std::vector<int64_t> result;
		int64_t position = start;
		for (int64_t i = 0; i < frames; ++i)
		{
			result.push_back(position);
			const bool cycles = right > left && position < right;
			position = cycles && position + 1 == right ? left : position + 1;
		}
		return result;
	}
}

TEST_CASE("MIDI parts hold pitch bend, pressure, program changes and SysEx as controller events", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId track = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
	const ObjectId part =
		idOf(run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 960}}), "part");
	const Json added = run(client, "controller.add",
		{{"part", part},
			{"controllers",
				{{{"position", 1}, {"number", 7}, {"value", 1.0}},
					{{"position", 2}, {"type", "pitchBend"}, {"value", 0.5}, {"channel", 3}},
					{{"position", 3}, {"type", "channelPressure"}, {"value", 0.25}},
					{{"position", 4}, {"type", "polyPressure"}, {"number", 61}, {"value", 1.0}},
					{{"position", 5}, {"type", "program"}, {"number", 12}, {"bank", 300}},
					{{"position", 6}, {"type", "program"}, {"number", 13}},
					{{"position", 7}, {"type", "sysEx"}, {"data", {0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7}}}}}})
						   .at("controllers");
	REQUIRE(added.size() == 7);
	CHECK(added[0].at("type") == "controller");
	CHECK(added[1].at("type") == "pitchBend");
	CHECK(added[4].at("bank") == 300);
	CHECK(!added[5].contains("bank"));
	CHECK(added[6].at("data") == Json{0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7});

	const RenderSnapshot& snapshot = engine.renderSnapshots().acquire();
	const std::vector<RenderController>& controllers = snapshot.channels[0].controllers;
	REQUIRE(controllers.size() == 7);
	CHECK(controllers[1].type == ControllerType::PitchBend);
	CHECK(controllers[1].value == 0x80000000U); // the center: no bend
	CHECK(controllers[1].channel == 3);
	CHECK(controllers[3].type == ControllerType::PolyPressure);
	CHECK(controllers[3].number == 61);
	CHECK(controllers[4].type == ControllerType::Program);
	CHECK(controllers[4].value == 300);
	CHECK(controllers[5].value == g_noBank);
	CHECK(controllers[6].data == std::vector<uint8_t>{0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7});

	// The project survives undo and redo with them.
	const Json before = run(client, "project.get");
	run(client, "history.undo");
	run(client, "history.redo");
	CHECK(run(client, "project.get") == before);

	const auto bad = [&](const Json& controller)
	{ return reject(client, "controller.add", {{"part", part}, {"controllers", {controller}}}); };
	CHECK_THAT(bad({{"position", 0}, {"type", "aftertouch"}, {"value", 0.5}}), ContainsSubstring("type"));
	CHECK_THAT(bad({{"position", 0}, {"type", "program"}, {"number", 1}, {"bank", 16384}}), ContainsSubstring("bank"));
	CHECK_THAT(bad({{"position", 0}, {"type", "program"}}), ContainsSubstring("number"));
	CHECK_THAT(bad({{"position", 0}, {"type", "pitchBend"}}), ContainsSubstring("value"));
	CHECK_THAT(bad({{"position", 0}, {"type", "sysEx"}, {"data", {0xF0, 0x01}}}), ContainsSubstring("0xF7"));
	CHECK_THAT(bad({{"position", 0}, {"type", "sysEx"}, {"data", {0xF0, 0x80, 0xF7}}}), ContainsSubstring("data"));
}

TEST_CASE("controller events keep only what their type uses, so saving and loading gives them back", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine;
	Client client(engine);
	const ObjectId track = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
	const ObjectId part =
		idOf(run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", 960}}), "part");
	run(client, "controller.add",
		{{"part", part},
			{"controllers",
				{{{"position", 1}, {"type", "pitchBend"}, {"number", 5}, {"value", 0.75}, {"channel", 2}},
					{{"position", 2}, {"type", "channelPressure"}, {"number", 9}, {"value", 0.5}},
					{{"position", 3}, {"type", "sysEx"}, {"number", 4}, {"value", 0.5}, {"channel", 3}, {"bank", 7},
						{"data", {0xF0, 0x01, 0xF7}}},
					{{"position", 4}, {"number", 7}, {"value", 0.5}, {"bank", 7}, {"data", {0xF0, 0xF7}}}}}});
	const auto controllers = [&engine] { return engine.renderSnapshots().acquire().channels[0].controllers; };
	const std::vector<RenderController> before = controllers();
	REQUIRE(before.size() == 4);
	CHECK(before[0].number == 0);
	CHECK(before[0].channel == 2);
	CHECK(before[1].number == 0);
	CHECK(before[2].number == 0);
	CHECK(before[2].value == 0);
	CHECK(before[2].channel == 0);
	CHECK(before[3].data.empty());

	const std::string file = (dir.path() / "song.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.load", {{"path", file}});
	const std::vector<RenderController> after = controllers();
	REQUIRE(after.size() == before.size());
	for (size_t i = 0; i < before.size(); ++i)
	{
		INFO("controller " << i);
		CHECK(after[i].type == before[i].type);
		CHECK(after[i].number == before[i].number);
		CHECK(after[i].value == before[i].value);
		CHECK(after[i].channel == before[i].channel);
		CHECK(after[i].data == before[i].data);
	}
}

TEST_CASE("instrument channels play a built-in instrument", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId instrument = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}}), "track");
	const Json changed =
		run(client, "channel.set", {{"channel", channelOf(client, instrument)}, {"instrument", "testSynth"}});
	CHECK(changed.at("channel").at("instrument") == "testSynth");
	CHECK(engine.renderSnapshots().acquire().channels[0].instrument == "testSynth");
	run(client, "channel.set", {{"channel", channelOf(client, instrument)}, {"instrument", ""}});
	CHECK(engine.renderSnapshots().acquire().channels[0].instrument.empty());

	CHECK_THAT(reject(client, "channel.set", {{"channel", channelOf(client, instrument)}, {"instrument", "sine"}}),
		ContainsSubstring("not an instrument"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", channelOf(client, instrument)}, {"instrument", "piano"}}),
		ContainsSubstring("no built-in processor piano"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", channelOf(client, audio)}, {"instrument", "testSynth"}}),
		ContainsSubstring("instrument track"));
}

TEST_CASE("notes reach the instrument at their exact sample, from instrument and MIDI tracks, for any block size",
	"[integration]")
{
	const int blockSize = GENERATE(1, 64, 100, 333);
	INFO("block size " << blockSize);
	Song song(blockSize);
	song.add(0, {100, 400, 60});
	song.add(0, {400, 425, 62}); // starts where the one before ends
	song.add(1, {250, 1000, 67});
	song.add(1, {975, 1200, 48});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 1500}});
	song.check(positions(0, 1500));
}

TEST_CASE("a muted or disabled MIDI track's notes don't reach its instrument; a soloed one's do", "[integration]")
{
	Song song(64);
	const auto [other, otherTrack] = song.addMidiTrack();
	song.add(0, {100, 400, 60});
	song.add(1, {200, 500, 64});
	song.add(other, {300, 600, 67});
	run(song.client, "channel.set", {{"channel", channelOf(song.client, song.midi)}, {"mute", true}});
	run(song.client, "track.set", {{"track", otherTrack}, {"enabled", false}});
	song.notes = {{100, 400, 60}};
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 700}});
	song.check(positions(0, 700));

	// Soloed, a MIDI track plays through its instrument, with the instrument track's own notes.
	Song soloed(64);
	soloed.add(0, {100, 400, 60});
	soloed.add(1, {200, 500, 64});
	soloed.addMidiTrack();
	run(soloed.client, "channel.set", {{"channel", channelOf(soloed.client, soloed.midi)}, {"solo", true}});
	run(soloed.client, "transport.play");
	run(soloed.client, "audio.render", {{"frames", 700}});
	soloed.check(positions(0, 700));
}

TEST_CASE(
	"Solo Editor of the key, drum and list editor plays only the editor's parts, through their tracks", "[integration]")
{
	// Reference manual p. 1191.
	const std::string content = GENERATE("key", "drum", "list");
	INFO(content);
	Song song(64);
	const auto [other, otherTrack] = song.addMidiTrack();
	song.add(0, {100, 400, 60});
	song.add(1, {200, 500, 64});
	song.add(other, {300, 600, 67});
	run(song.client, "editor.open",
		{{"editor", "window"}, {"parts", {song.part(1), song.part(other)}}, {"activePart", song.part(1)}});
	const Json solo = GENERATE(Json{{"soloEditorMode", "allParts"}},
		Json{{"soloEditorMode", "editingMode"}, {"editingMode", "activePart"}}, Json{{"soloEditor", false}}, Json());
	Json view = {{"editor", "window"}, {"content", content}, {"soloEditor", true}};
	if (!solo.is_null())
		view.update(solo);
	run(song.client, "editor.set", view);
	if (solo.is_null()) // 'Edit Solo'/'Record in MIDI Editors' Follow Focus (p. 1595)
		run(song.client, "editor.suspend", {{"suspended", true}});
	if (solo.contains("editingMode"))
		song.notes = {{200, 500, 64}};
	else if (!solo.is_null() && !solo.contains("soloEditor"))
		song.notes = {{200, 500, 64}, {300, 600, 67}};
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 700}});
	song.check(positions(0, 700));
	const Json project = run(song.client, "project.get");
	for (const Json& track : project.at("tracks"))
		CHECK(!track.value("solo", false));
}

TEST_CASE("notes held as Solo Editor goes on play to their ends, and closing the editor ends the solo", "[integration]")
{
	Song song(64);
	song.add(0, {100, 1200, 60}); // held as the solo goes on: its note-off comes, as a removed note's does
	song.add(0, {700, 900, 62});
	song.add(0, {1500, 1800, 65});
	song.add(1, {200, 2000, 64});
	run(song.client, "editor.open", {{"editor", "window"}, {"parts", {song.part(1)}}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 640}});
	run(song.client, "editor.set", {{"editor", "window"}, {"soloEditor", true}});
	run(song.client, "audio.render", {{"frames", 640}});
	run(song.client, "editor.close", {{"editor", "window"}});
	run(song.client, "audio.render", {{"frames", 1000}});
	song.notes = {{100, 1200, 60}, {1500, 1800, 65}, {200, 2000, 64}};
	song.check(positions(0, 2280));
}

TEST_CASE("muted, soloed-out and disabled MIDI tracks send their instrument no automation, MIDI volume, pan or program",
	"[integration]")
{
	Song song(64);
	const auto [mutedPart, muted] = song.addMidiTrack();
	const auto [disabledPart, disabled] = song.addMidiTrack();
	song.add(1, {100, 400, 60});
	song.add(mutedPart, {200, 500, 64});
	song.add(disabledPart, {300, 600, 67});
	// The muted one's part plays a controller in the first block, which its mute keeps for when it is heard again.
	song.addControllers(mutedPart, {{{"position", ticks(25)}, {"number", 1}, {"value", 1.0}}});
	const auto lane = [&song](ObjectId track, const Json& target, double value)
	{
		run(song.client, "automationPoint.add",
			{{"lane", idOf(run(song.client, "automationLane.add", {{"track", track}, {"target", target}}), "lane")},
				{"points", {{{"position", 0}, {"value", value}}}}});
	};
	// A CC 7 lane on each MIDI track: 64 on the one that plays, 32 on the muted one and 95 on the disabled one, which
	// have a MIDI pan of 20 and a program too. The muted one has pitch bend and channel pressure lanes as well.
	for (const auto& [track, value] : {std::pair{song.midi, 0.5}, std::pair{muted, 0.25}, std::pair{disabled, 0.75}})
		lane(track, {{"type", "controller"}, {"number", 7}}, value);
	lane(muted, {{"type", "pitchBend"}}, 0.75);
	lane(muted, {{"type", "channelPressure"}}, 0.5);
	for (const ObjectId track : {muted, disabled})
		run(song.client, "channel.set", {{"channel", channelOf(song.client, track)}, {"midiPan", 20}, {"program", 5}});
	run(song.client, "channel.set", {{"channel", channelOf(song.client, muted)}, {"mute", true}});
	run(song.client, "track.set", {{"track", disabled}, {"enabled", false}});
	run(song.client, "midi.capture", {{"start", true}});
	const auto played = [&song] { return controllersPlayed(song.client); };
	run(song.client, "transport.play");
	CHECK(played() == ControllerBytes{{0xB0, 7, 64}});

	// Soloing the track that plays silences the muted one even unmuted, also what its mute kept.
	run(song.client, "channel.set", {{"channel", channelOf(song.client, song.midi)}, {"solo", true}});
	run(song.client, "channel.set", {{"channel", channelOf(song.client, muted)}, {"mute", false}});
	CHECK(played().empty());
	CHECK(played().empty());

	// Heard or enabled again, a track sends them, each once: playback started while it was silent.
	run(song.client, "channel.set", {{"channel", channelOf(song.client, song.midi)}, {"solo", false}});
	CHECK(played() ==
		ControllerBytes{{0xB0, 1, 127}, {0xB0, 7, 32}, {0xB0, 10, 20}, {0xC0, 5}, {0xD0, 64}, {0xE0, 127, 95}});
	run(song.client, "track.set", {{"track", disabled}, {"enabled", true}});
	CHECK(played() == ControllerBytes{{0xB0, 7, 95}, {0xB0, 10, 20}, {0xC0, 5}});
}

TEST_CASE("a MIDI track disabled while its mute kept values sends them once it is enabled again", "[integration]")
{
	const int blockSize = GENERATE(17, 64);
	CAPTURE(blockSize);
	Song song(blockSize);
	const ObjectId channel = channelOf(song.client, song.midi);
	// No channel values to chase: CC 1 from the track's MIDI input is what its mute keeps for unmuting.
	run(song.client, "channel.set", {{"channel", channel}, {"mute", true}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 64}});
	run(song.client, "midi.inject",
		{{"channel", channel}, {"messages", {{{"position", 0}, {"bytes", {0xB0, 1, 100}}}}}});
	CHECK(controllersPlayed(song.client, false).empty());
	// Disabled and unmuted, it sends nothing; what its mute kept waits until it is enabled again.
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", false}});
	run(song.client, "channel.set", {{"channel", channel}, {"mute", false}});
	CHECK(controllersPlayed(song.client, false).empty());
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", true}});
	CHECK(controllersPlayed(song.client, false) == ControllerBytes{{0xB0, 1, 100}});
	CHECK(controllersPlayed(song.client, false).empty());
}

TEST_CASE("a poly pressure lane sends its pitch's pressure to the instrument, on the MIDI track's MIDI channel",
	"[integration]")
{
	Song song(64);
	const ObjectId lane = idOf(run(song.client, "automationLane.add",
								   {{"track", song.midi}, {"target", {{"type", "polyPressure"}, {"number", 62}}}}),
		"lane");
	run(song.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.5}, {"shape", "step"}},
					{{"position", ticks(100)}, {"value", 1.0}, {"shape", "step"}}}}});
	// A MIDI track set to a MIDI channel plays it there, as its controller lanes.
	run(song.client, "channel.set", {{"channel", channelOf(song.client, song.midi)}, {"midiChannel", 2}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 128}});
	std::vector<Played> pressures;
	for (const Played& played : captured(song.client))
		if ((played.bytes.at(0) & 0xF0) == 0xA0)
			pressures.push_back(played);
	CHECK(pressures == std::vector<Played>{{0, {0xA2, 62, 64}}, {100, {0xA2, 62, 127}}});
}

TEST_CASE("a MIDI track heard again keeps its parts' program and controllers, and sends what changed meanwhile",
	"[integration]")
{
	Song song(64);
	const ObjectId channel = channelOf(song.client, song.midi);
	// The part plays program 9 and CC 7 at 100 where it starts, over the channel's program 5 and MIDI volume 50.
	run(song.client, "controller.add",
		{{"part", song.part(1)},
			{"controllers",
				{{{"position", 0}, {"type", "program"}, {"number", 9}},
					{{"position", 0}, {"number", 7}, {"value", 1.0}}}}});
	run(song.client, "channel.set", {{"channel", channel}, {"program", 5}, {"midiVolume", 50}, {"midiPan", 20}});
	run(song.client, "midi.capture", {{"start", true}});
	const auto played = [&song] { return controllersPlayed(song.client); };
	const auto mute = [&](bool on) { run(song.client, "channel.set", {{"channel", channel}, {"mute", on}}); };
	run(song.client, "transport.play");
	CHECK(played() == ControllerBytes{{0xB0, 7, 50}, {0xB0, 7, 127}, {0xB0, 10, 20}, {0xC0, 5}, {0xC0, 9}});

	// Muted and unmuted, it sends nothing again, so the part's program and CC 7 stay.
	mute(true);
	CHECK(played().empty());
	mute(false);
	CHECK(played().empty());

	// What changed while it was muted goes out once it is heard: a new MIDI volume alone, a new program with the
	// controllers after it.
	mute(true);
	run(song.client, "channel.set", {{"channel", channel}, {"midiVolume", 60}});
	CHECK(played().empty());
	mute(false);
	CHECK(played() == ControllerBytes{{0xB0, 7, 60}});
	mute(true);
	run(song.client, "channel.set", {{"channel", channel}, {"program", 6}});
	CHECK(played().empty());
	mute(false);
	CHECK(played() == ControllerBytes{{0xB0, 7, 60}, {0xB0, 10, 20}, {0xC0, 6}});

	// Playback that jumps while it is muted: heard again, it sends what a jump sends, the channel's values, then the
	// part's program and CC 7 before the position, which its instrument chases (track-list.md); its strip forgets what
	// its mute kept of those kinds, so each goes out once.
	mute(true);
	run(song.client, "transport.locate", {{"position", 0}});
	CHECK(played().empty());
	mute(false);
	CHECK(controllersPlayed(song.client, false) ==
		ControllerBytes{{0xC0, 6}, {0xB0, 7, 60}, {0xB0, 10, 20}, {0xB0, 7, 127}, {0xC0, 9}});

	// Changed while muted and changed back, nothing changed since it was last heard: MIDI volume, pan, program and
	// bank.
	mute(true);
	run(song.client, "channel.set", {{"channel", channel}, {"midiVolume", 70}});
	run(song.client, "history.undo");
	run(song.client, "channel.set", {{"channel", channel}, {"midiPan", 40}});
	run(song.client, "history.undo");
	run(song.client, "channel.set", {{"channel", channel}, {"program", 8}, {"bank", 2}});
	run(song.client, "history.undo");
	CHECK(played().empty());
	mute(false);
	CHECK(played().empty());

	// Transport stopped: a disabled track's new program and MIDI volume reach the instrument once it is enabled.
	run(song.client, "transport.stop");
	played();
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", false}});
	run(song.client, "channel.set", {{"channel", channel}, {"program", 7}, {"midiVolume", 70}});
	CHECK(played().empty());
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", true}});
	CHECK(played() == ControllerBytes{{0xB0, 7, 70}, {0xB0, 10, 20}, {0xC0, 7}});
}

TEST_CASE("a MIDI track heard again after playback moved while it was silent chases its parts where playback is",
	"[integration]")
{
	const int blockSize = GENERATE(17, 64);
	// Disabled, its parts aren't in the snapshot and are chased; muted by its button, they play into the mute, whose
	// strip sends the latest values it dropped (automation.md).
	const bool button = GENERATE(false, true);
	INFO("block size " << blockSize << (button ? ", muted" : ", disabled"));
	Song song(blockSize);
	const ObjectId channel = channelOf(song.client, song.midi);
	// The part: program 9 and CC 7 at 127 where it starts, CC 7 at 64 at 2000; the channel: program 5, MIDI volume 50
	// and pan 20, which go out first.
	run(song.client, "controller.add",
		{{"part", song.part(1)},
			{"controllers",
				{{{"position", 0}, {"type", "program"}, {"number", 9}},
					{{"position", 0}, {"number", 7}, {"value", 1.0}},
					{{"position", ticks(2000)}, {"number", 7}, {"value", 0.5}}}}});
	run(song.client, "channel.set", {{"channel", channel}, {"program", 5}, {"midiVolume", 50}, {"midiPan", 20}});
	run(song.client, "midi.capture", {{"start", true}});
	const auto played = [&song] { return controllersPlayed(song.client, false); };
	const auto mute = [&](bool on)
	{
		if (button)
			run(song.client, "channel.set", {{"channel", channel}, {"mute", on}});
		else
			run(song.client, "track.set", {{"track", song.midi}, {"enabled", !on}});
	};
	const auto pastTheSecondCc7 = [&song]
	{
		run(song.client, "audio.render", {{"frames", 2100}});
		run(song.client, "midi.capture");
	};
	const ControllerBytes channelValues = {{0xC0, 5}, {0xB0, 7, 50}, {0xB0, 10, 20}};
	ControllerBytes chased = channelValues;
	chased.insert(chased.end(), {{0xC0, 9}, {0xB0, 7, 64}});

	// Playback started while it was muted.
	mute(true);
	run(song.client, "transport.play");
	pastTheSecondCc7();
	mute(false);
	CHECK(played() == chased);
	CHECK(played().empty());

	// Stopped and located while it was muted: chased at the cursor, with what is there.
	mute(true);
	run(song.client, "transport.stop");
	run(song.client, "transport.locate", {{"position", 2000}});
	CHECK(played().empty());
	mute(false);
	CHECK(played() == chased);

	// A stop where playback ended moves nothing, as for the sequencer: heard at the stop or heard again after it, the
	// instrument keeps the part's program and CC 7 (playback.md).
	run(song.client, "transport.play");
	pastTheSecondCc7();
	run(song.client, "transport.stop");
	CHECK(played().empty());
	run(song.client, "transport.play");
	pastTheSecondCc7();
	mute(true);
	run(song.client, "transport.stop");
	CHECK(played().empty());
	mute(false);
	CHECK(played().empty());

	// A cycle jump while it is silent: chased where playback is when it is heard again, with the part's first CC 7;
	// at one position the chase sends controllers before programs.
	run(song.client, "transport.set", {{"left", 0}, {"right", 2500}, {"cycle", true}});
	run(song.client, "transport.locate", {{"position", 2100}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 100}});
	run(song.client, "midi.capture");
	mute(true);
	run(song.client, "audio.render", {{"frames", 500}}); // through the jump to 0, on to 200
	CHECK(played().empty());
	mute(false);
	ControllerBytes fromTheStart = channelValues;
	fromTheStart.insert(fromTheStart.end(), {{0xB0, 7, 127}, {0xC0, 9}});
	CHECK(played() == fromTheStart);
	run(song.client, "transport.stop");
	run(song.client, "transport.set", {{"cycle", false}});

	// Silent while playback runs on over the part's CC 7 at 2000, without a move: disabled, its parts weren't
	// played, so they are chased once it is heard again, as after a move (the reference manual, p. 1610, chases when
	// soloing too); muted by its button, the CC 7 played into its mute, which sends it.
	run(song.client, "transport.locate", {{"position", 1000}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 500}});
	run(song.client, "midi.capture");
	mute(true);
	run(song.client, "audio.render", {{"frames", 1000}});
	CHECK(played().empty());
	mute(false);
	CHECK(played() == (button ? ControllerBytes{{0xB0, 7, 64}} : chased));
	run(song.client, "transport.stop");

	// Without chasing, the channel's values alone, as at a jump. Muted by its button, its strip sends the program and
	// CC 7 that played into its mute, which it keeps as nothing chases them, after the channel's values, so they win.
	for (const char* key : {"midi.chaseControllers", "midi.chasePrograms"})
		run(song.client, "settings.set", {{"key", key}, {"value", false}});
	mute(true);
	run(song.client, "transport.locate", {{"position", 0}});
	run(song.client, "transport.play");
	pastTheSecondCc7();
	mute(false);
	ControllerBytes unchased = channelValues;
	if (button)
		unchased.insert(unchased.end(), {{0xC0, 9}, {0xB0, 7, 64}});
	CHECK(played() == unchased);
	// The same with the transport stopped before it is heard again: the channel's values, which go out while it
	// stands, come first too.
	mute(true);
	run(song.client, "transport.locate", {{"position", 0}});
	run(song.client, "transport.play");
	pastTheSecondCc7();
	run(song.client, "transport.stop");
	CHECK(played().empty());
	mute(false);
	CHECK(played() == unchased);
	for (const char* key : {"midi.chaseControllers", "midi.chasePrograms"})
		run(song.client, "settings.reset", {{"key", key}});

	// Another track on the instrument with a later program change and CC 1: the program comes back after the
	// channel's, as at a jump; its CC 1, which the track's channel doesn't send, isn't chased, and the part's CC 7 is.
	const int otherPart = song.addMidiTrack().first;
	run(song.client, "controller.add",
		{{"part", song.part(otherPart)},
			{"controllers",
				{{{"position", ticks(1000)}, {"type", "program"}, {"number", 3}},
					{{"position", ticks(1000)}, {"number", 1}, {"value", 1.0}}}}});
	mute(true);
	run(song.client, "transport.locate", {{"position", 0}});
	run(song.client, "transport.play");
	pastTheSecondCc7();
	mute(false);
	ControllerBytes afterTheOther = channelValues;
	afterTheOther.insert(afterTheOther.end(), {{0xC0, 3}, {0xB0, 7, 64}});
	CHECK(played() == afterTheOther);
}

TEST_CASE("a MIDI track on a MIDI channel heard again after a move chases on that channel", "[integration]")
{
	// Disabled, its parts are chased; muted by its button, its strip sends the latest values that played into the mute,
	// forgetting the kinds its channel sent (ChannelStrip::chasedWhenHeard).
	const bool button = GENERATE(false, true);
	INFO((button ? "muted" : "disabled"));
	Song song(64);
	const ObjectId channel = channelOf(song.client, song.midi);
	// The part: program 9 and CC 7 at 127 where it starts, CC 7 at 64 at 2000, on MIDI channel 1; the track plays them
	// on channel 3, where its program 5, MIDI volume 50 and pan 20 go out first.
	run(song.client, "controller.add",
		{{"part", song.part(1)},
			{"controllers",
				{{{"position", 0}, {"type", "program"}, {"number", 9}},
					{{"position", 0}, {"number", 7}, {"value", 1.0}},
					{{"position", ticks(2000)}, {"number", 7}, {"value", 0.5}}}}});
	run(song.client, "channel.set",
		{{"channel", channel}, {"program", 5}, {"midiVolume", 50}, {"midiPan", 20}, {"midiChannel", 2}});
	// Another track on Any with a later program change and CC 7 on channel 1, and one on channel 3 with a later pan.
	const int any = song.addMidiTrack().first;
	run(song.client, "controller.add",
		{{"part", song.part(any)},
			{"controllers",
				{{{"position", ticks(1000)}, {"type", "program"}, {"number", 3}},
					{{"position", ticks(1000)}, {"number", 7}, {"value", 1.0}}}}});
	const auto [third, thirdTrack] = song.addMidiTrack();
	run(song.client, "channel.set", {{"channel", channelOf(song.client, thirdTrack)}, {"midiChannel", 2}});
	run(song.client, "controller.add",
		{{"part", song.part(third)}, {"controllers", {{{"position", ticks(1000)}, {"number", 10}, {"value", 0.0}}}}});
	run(song.client, "midi.capture", {{"start", true}});

	const auto mute = [&](bool on)
	{
		if (button)
			run(song.client, "channel.set", {{"channel", channel}, {"mute", on}});
		else
			run(song.client, "track.set", {{"track", song.midi}, {"enabled", !on}});
	};

	// Silent while playback starts and passes them all, then heard again.
	mute(true);
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 2100}});
	run(song.client, "midi.capture");
	mute(false);
	// Its values on its channel, then its part's program and latest CC 7 there, and the third track's pan, the latest
	// of a kind its channel sent; not the other track's program and CC 7 on channel 1.
	CHECK(controllersPlayed(song.client, false) ==
		ControllerBytes{{0xC2, 5}, {0xB2, 7, 50}, {0xB2, 10, 20}, {0xC2, 9}, {0xB2, 10, 0}, {0xB2, 7, 64}});
}

TEST_CASE("a pedal that the chase of a MIDI track heard again presses goes up when the track is muted", "[integration]")
{
	const int blockSize = GENERATE(17, 64);
	CAPTURE(blockSize);
	Song song(blockSize);
	const ObjectId channel = channelOf(song.client, song.midi);
	// The part holds the sustain pedal down from its start; the channel's MIDI volume goes out first.
	run(song.client, "controller.add",
		{{"part", song.part(1)}, {"controllers", {{{"position", 0}, {"number", 64}, {"value", 1.0}}}}});
	run(song.client, "channel.set", {{"channel", channel}, {"midiVolume", 50}});
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", false}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 500}});
	run(song.client, "midi.capture");
	const auto played = [&song] { return controllersPlayed(song.client, false); };
	const auto mute = [&](bool on) { run(song.client, "channel.set", {{"channel", channel}, {"mute", on}}); };

	// Enabled after playback started: its parts are chased, the pedal pressed once.
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", true}});
	CHECK(played() == ControllerBytes{{0xB0, 7, 50}, {0xB0, 64, 127}});
	// Its mute releases the pedal, and unmuting presses it again.
	mute(true);
	CHECK(played() == ControllerBytes{{0xB0, 64, 0}});
	mute(false);
	CHECK(played() == ControllerBytes{{0xB0, 64, 127}});
}

TEST_CASE("a MIDI track heard again while the transport stands presses its pedal once, which its mute releases",
	"[integration]")
{
	const int blockSize = GENERATE(17, 64);
	CAPTURE(blockSize);
	Song song(blockSize);
	const ObjectId channel = channelOf(song.client, song.midi);
	// The sustain pedal goes down before the cursor; the channel's MIDI volume goes out first.
	run(song.client, "controller.add",
		{{"part", song.part(1)}, {"controllers", {{{"position", ticks(100)}, {"number", 64}, {"value", 1.0}}}}});
	run(song.client, "channel.set", {{"channel", channel}, {"midiVolume", 50}});
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", false}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.locate", {{"position", 1000}}); // a move while it is disabled
	run(song.client, "audio.render", {{"frames", 128}});
	run(song.client, "midi.capture");
	const auto played = [&song] { return controllersPlayed(song.client, false); };
	const auto mute = [&](bool on) { run(song.client, "channel.set", {{"channel", channel}, {"mute", on}}); };

	run(song.client, "track.set", {{"track", song.midi}, {"enabled", true}});
	CHECK(played() == ControllerBytes{{0xB0, 7, 50}, {0xB0, 64, 127}});
	CHECK(played().empty());
	mute(true);
	CHECK(played() == ControllerBytes{{0xB0, 64, 0}});
	mute(false);
	CHECK(played() == ControllerBytes{{0xB0, 64, 127}});
}

TEST_CASE("a MIDI track muted by its button and disabled or soloed out at a move, heard first and unmuted later, "
		  "has its parts chased once",
	"[integration]")
{
	const int blockSize = GENERATE(17, 64);
	const bool solo = GENERATE(false, true);
	CAPTURE(blockSize, solo);
	Song song(blockSize);
	const ObjectId channel = channelOf(song.client, song.midi);
	// A MIDI track alone on its own output silences the others while it is soloed.
	const ObjectId other = solo ? idOf(run(song.client, "track.add", {{"type", "midi"}}), "track") : 0;
	if (solo)
		run(song.client, "channel.set", {{"channel", channelOf(song.client, other)}, {"solo", true}});
	// CC 1, which the channel doesn't send, so only the chase of a track whose parts weren't played sends it.
	run(song.client, "controller.add",
		{{"part", song.part(1)}, {"controllers", {{{"position", 0}, {"number", 1}, {"value", 1.0}}}}});
	run(song.client, "channel.set", {{"channel", channel}, {"midiVolume", 50}});
	run(song.client, "channel.set", {{"channel", channel}, {"mute", true}});
	if (!solo)
		run(song.client, "track.set", {{"track", song.midi}, {"enabled", false}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play"); // a move while it is silent
	run(song.client, "audio.render", {{"frames", 500}});
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", true}});
	if (solo)
		run(song.client, "channel.set", {{"channel", channelOf(song.client, other)}, {"solo", false}});
	run(song.client, "audio.render", {{"frames", 64}});
	run(song.client, "midi.capture");
	run(song.client, "transport.stop"); // a stop while only its button mutes it
	CHECK(controllersPlayed(song.client, false).empty());
	run(song.client, "channel.set", {{"channel", channel}, {"mute", false}});
	CHECK(controllersPlayed(song.client, false) == ControllerBytes{{0xB0, 7, 50}, {0xB0, 1, 127}});
}

TEST_CASE("a MIDI track's mute automation silences its notes from the point's sample and ends those that sound",
	"[integration]")
{
	const int blockSize = GENERATE(64, 333);
	const bool button = GENERATE(false, true); // the lane overrides the mute button
	INFO("block size " << blockSize << (button ? ", mute button on" : ""));
	Song song(blockSize);
	song.add(0, {100, 1800, 60});  // the instrument track's own note plays on
	song.add(1, {200, 1500, 64});  // sounds where the mute starts
	song.add(1, {1200, 1400, 65}); // starts while muted
	song.add(1, {1700, 1900, 67}); // after the mute
	run(song.client, "channel.set", {{"channel", channelOf(song.client, song.midi)}, {"mute", button}});
	const ObjectId lane =
		idOf(run(song.client, "automationLane.add", {{"track", song.midi}, {"target", {{"type", "mute"}}}}), "lane");
	run(song.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}}, {{"position", ticks(1000)}, {"value", 1.0}},
					{{"position", ticks(1600)}, {"value", 0.0}}}}});
	song.notes = {{100, 1800, 60}, {200, 1000, 64}, {1700, 1900, 67}};
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 2000}});
	song.check(positions(0, 2000));
}

TEST_CASE("a MIDI track's mute releases the pedals that hold notes and ends the notes at its sample; unmuting presses "
		  "them again",
	"[integration]")
{
	const int blockSize = GENERATE(64, 333);
	// A mute lane from 1000 to 1600, the same over the mute button, or the button pressed at 1000 and released at
	// 1600; playing from 0, or from 300, where the pedals are down already and chased.
	const int mode = GENERATE(0, 1, 2);
	const int64_t from = GENERATE(0, 300);
	INFO("block size " << blockSize << ", "
					   << (mode == 0 ? "mute lane" : (mode == 1 ? "lane over the button" : "button"))
					   << ", playing from " << from);
	Song song(blockSize);
	const ObjectId channel = channelOf(song.client, song.midi);
	song.add(1, {400, 1500, 64}); // sounds where the mute starts
	// Sustain and sostenuto down, and hold 2 down and up again.
	song.addControllers(1,
		{{{"position", ticks(100)}, {"number", 64}, {"value", 1.0}},
			{{"position", ticks(150)}, {"number", 66}, {"value", 1.0}},
			{{"position", ticks(175)}, {"number", 69}, {"value", 1.0}},
			{{"position", ticks(200)}, {"number", 69}, {"value", 0.0}}});
	if (mode < 2)
	{
		run(song.client, "channel.set", {{"channel", channel}, {"mute", mode == 1}});
		const ObjectId lane = idOf(
			run(song.client, "automationLane.add", {{"track", song.midi}, {"target", {{"type", "mute"}}}}), "lane");
		run(song.client, "automationPoint.add",
			{{"lane", lane},
				{"points",
					{{{"position", 0}, {"value", 0.0}}, {{"position", ticks(1000)}, {"value", 1.0}},
						{{"position", ticks(1600)}, {"value", 0.0}}}}});
	}
	run(song.client, "transport.locate", {{"position", from}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	// Frames on the device: playback starts at frame 0.
	const int64_t mute = 1000 - from;
	const int64_t unmute = 1600 - from;
	if (mode == 2)
	{
		run(song.client, "audio.render", {{"frames", mute}});
		run(song.client, "channel.set", {{"channel", channel}, {"mute", true}});
		run(song.client, "audio.render", {{"frames", unmute - mute}});
		run(song.client, "channel.set", {{"channel", channel}, {"mute", false}});
		run(song.client, "audio.render", {{"frames", 2000 - unmute}});
	}
	else
	{
		run(song.client, "audio.render", {{"frames", 2000}});
	}

	std::vector<Played> after;
	for (const Played& played : captured(song.client))
		if (played.position >= mute)
			after.push_back(played);
	// The note-off first, then the pedals going up, so the note ends at once; unmuting presses them again.
	CHECK(after ==
		std::vector<Played>{{mute, {0x80, 64, 0}}, {mute, {0xB0, 64, 0}}, {mute, {0xB0, 66, 0}},
			{unmute, {0xB0, 64, 127}}, {unmute, {0xB0, 66, 127}}});
}

TEST_CASE("unmuting a MIDI track sends the latest values of the controllers, programs and pitch bends its mute "
		  "dropped, from its parts and its input",
	"[integration]")
{
	const int blockSize = GENERATE(64, 333);
	const bool button = GENERATE(false, true); // the button, or a mute lane from 1000 to 1600
	INFO("block size " << blockSize << (button ? ", mute button" : ", mute automation"));
	Song song(blockSize);
	const ObjectId channel = channelOf(song.client, song.midi);
	song.addControllers(1,
		{{{"position", ticks(500)}, {"number", 1}, {"value", 0.25}}, // before the mute
			{{"position", ticks(1100)}, {"type", "pitchBend"}, {"value", 0.75}},
			{{"position", ticks(1200)}, {"type", "program"}, {"number", 7}},
			{{"position", ticks(1300)}, {"number", 1}, {"value", 0.5}},
			{{"position", ticks(1400)}, {"number", 1}, {"value", 1.0}}, // the latest wins
			{{"position", ticks(1600)}, {"number", 2}, {"value", 1.0}}, // where it unmutes, after what it sends
			{{"position", ticks(1800)}, {"number", 1}, {"value", 0.0}}});
	song.add(1, {1150, 1250, 60}); // nor do notes play
	// The track's MIDI input: a controller and a note while muted.
	run(song.client, "midi.inject",
		{{"channel", channel},
			{"messages",
				{{{"position", 1150}, {"bytes", {0xB0, 11, 100}}}, {{"position", 1160}, {"bytes", {0x90, 70, 100}}},
					{{"position", 1170}, {"bytes", {0x80, 70, 0}}}}}});
	if (button)
	{
		run(song.client, "channel.set", {{"channel", channel}, {"mute", true}});
	}
	else
	{
		const ObjectId lane = idOf(
			run(song.client, "automationLane.add", {{"track", song.midi}, {"target", {{"type", "mute"}}}}), "lane");
		run(song.client, "automationPoint.add",
			{{"lane", lane},
				{"points",
					{{{"position", 0}, {"value", 0.0}}, {{"position", ticks(1000)}, {"value", 1.0}},
						{{"position", ticks(1600)}, {"value", 0.0}}}}});
	}
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	if (button)
	{
		run(song.client, "audio.render", {{"frames", 1600}});
		run(song.client, "channel.set", {{"channel", channel}, {"mute", false}});
		run(song.client, "audio.render", {{"frames", 400}});
	}
	else
	{
		run(song.client, "audio.render", {{"frames", 2000}});
	}

	// In the order of their latest events: the button drops the controller at 500 already, which the one at 1400
	// replaces. Then the controller where it unmutes.
	std::vector<Played> expected;
	if (!button)
		expected.push_back({500, {0xB0, 1, 32}});
	const std::vector<std::vector<int>> sent{{0xE0}, {0xB0, 11, 100}, {0xC0, 7}, {0xB0, 1, 127}, {0xB0, 2, 127}};
	for (const std::vector<int>& bytes : sent)
		expected.push_back({1600, bytes});
	expected.push_back({1800, {0xB0, 1, 0}});
	CHECK(captured(song.client) == expected);
}

TEST_CASE(
	"unmuting a MIDI track sends channel pressure, a program with its bank and the pitch bend's value its mute dropped",
	"[integration]")
{
	const int blockSize = GENERATE(64, 333);
	CAPTURE(blockSize);
	Song song(blockSize);
	const ObjectId channel = channelOf(song.client, song.midi);
	song.addControllers(1,
		{{{"position", ticks(1100)}, {"type", "pitchBend"}, {"value", 0.75}},
			{{"position", ticks(1150)}, {"type", "channelPressure"}, {"value", 0.5}},
			{{"position", ticks(1200)}, {"type", "program"}, {"number", 7}, {"bank", 300}}});
	run(song.client, "channel.set", {{"channel", channel}, {"mute", true}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 1600}});
	run(song.client, "channel.set", {{"channel", channel}, {"mute", false}});
	run(song.client, "audio.render", {{"frames", 64}});
	CHECK(capturedMessages(song.client) ==
		std::vector<Played>{{1600, {0xE0, 127, 95}}, {1600, {0xD0, 64}}, {1600, {0xB0, 0, 2}}, {1600, {0xB0, 32, 44}},
			{1600, {0xC0, 7}}});
}

TEST_CASE("a MIDI track muted by its button or by its mute lane where playback lands is left out of the instrument's "
		  "chase, which its strip sends when it is heard again",
	"[integration]")
{
	const bool lane = GENERATE(false, true);
	INFO((lane ? "mute lane" : "mute button"));
	Song song(64);
	const ObjectId channel = channelOf(song.client, song.midi);
	song.addControllers(1,
		{{{"position", ticks(100)}, {"type", "pitchBend"}, {"value", 0.75}},
			{{"position", ticks(200)}, {"number", 1}, {"value", 1.0}}});
	song.addControllers(0, {{{"position", ticks(300)}, {"number", 7}, {"value", 1.0}}}); // the instrument track's
	ObjectId muting = 0;
	if (lane)
	{
		muting = idOf(
			run(song.client, "automationLane.add", {{"track", song.midi}, {"target", {{"type", "mute"}}}}), "lane");
		run(song.client, "automationPoint.add", {{"lane", muting}, {"points", {{{"position", 0}, {"value", 1.0}}}}});
	}
	else
	{
		run(song.client, "channel.set", {{"channel", channel}, {"mute", true}});
	}
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "audio.render", {{"frames", 64}});
	run(song.client, "transport.locate", {{"position", 1000}});
	run(song.client, "audio.render", {{"frames", 64}});
	// The instrument chases its own track's controllers, not those of the track muted at the landing position: its
	// strip keeps its own chase alone.
	CHECK(captured(song.client) == std::vector<Played>{{64, {0xB0, 7, 127}}});
	if (lane)
		run(song.client, "automationLane.set", {{"lane", muting}, {"read", false}});
	else
		run(song.client, "channel.set", {{"channel", channel}, {"mute", false}});
	run(song.client, "audio.render", {{"frames", 64}});
	CHECK(captured(song.client) == std::vector<Played>{{128, {0xE0}}, {128, {0xB0, 1, 127}}});
}

TEST_CASE("a mute lane that mutes at the landing position leaves its instrument track's chase alone and keeps its own "
		  "track's values for unmuting",
	"[integration]")
{
	const int blockSize = GENERATE(64, 17);
	CAPTURE(blockSize);
	Song song(blockSize);
	const ObjectId lane =
		idOf(run(song.client, "automationLane.add", {{"track", song.midi}, {"target", {{"type", "mute"}}}}), "lane");
	run(song.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}}, {{"position", ticks(1000)}, {"value", 1.0}},
					{{"position", ticks(2000)}, {"value", 0.0}}}}});
	// The muted track: CC 7 at 127 and a pedal before the landing position, and CC 7 at 64 exactly at it. The
	// instrument track's own CC 7 is older; the muted track's event at the landing position must not keep it from
	// being chased.
	song.addControllers(1,
		{{{"position", ticks(100)}, {"number", 7}, {"value", 1.0}},
			{{"position", ticks(200)}, {"number", 64}, {"value", 1.0}},
			{{"position", ticks(1500)}, {"number", 7}, {"value", 0.5}}});
	song.addControllers(0, {{{"position", ticks(50)}, {"number", 7}, {"value", 0.25}}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.locate", {{"position", 1500}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 600}});
	// At the landing position the instrument track's own CC 7 alone; where the lane unmutes, the muted track's chase
	// kept by its strip.
	const std::vector<Played> played = captured(song.client);
	CHECK(played == std::vector<Played>{{0, {0xB0, 7, 32}}, {500, {0xB0, 64, 127}}, {500, {0xB0, 7, 64}}});
}

TEST_CASE("a cycle jump whose landing position a mute lane mutes leaves its track out of the instrument's chase",
	"[integration]")
{
	Song song(64);
	const ObjectId lane =
		idOf(run(song.client, "automationLane.add", {{"track", song.midi}, {"target", {{"type", "mute"}}}}), "lane");
	run(song.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}}, {{"position", ticks(1000)}, {"value", 1.0}},
					{{"position", ticks(2000)}, {"value", 0.0}}}}});
	song.addControllers(1,
		{{{"position", ticks(100)}, {"number", 7}, {"value", 1.0}},
			{{"position", ticks(200)}, {"number", 64}, {"value", 1.0}}});
	song.addControllers(0, {{{"position", ticks(50)}, {"number", 7}, {"value", 0.25}}});
	run(song.client, "transport.set", {{"left", 1300}, {"right", 1700}, {"cycle", true}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.locate", {{"position", 900}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 768}}); // to 1668, before the block with the cycle jump
	CHECK(!captured(song.client).empty());               // the unmuted start's chase
	run(song.client, "audio.render", {{"frames", 128}}); // the jump to 1300 inside the muted stretch
	const std::vector<Played> played = captured(song.client);
	REQUIRE(played.size() == 1);
	CHECK(played.front().bytes == std::vector<int>{0xB0, 7, 32});
}

namespace
{
	// The values of a controller the instrument got since the last call.
	std::vector<int> controllerValues(Client& client, int number)
	{
		std::vector<int> values;
		for (const Played& played : captured(client))
			if (played.bytes.size() == 3 && played.bytes[0] == 0xB0 && played.bytes[1] == number)
				values.push_back(played.bytes[2]);
		return values;
	}

	// Plays from 0 and locates to position while playing; returns the values of the controller the jump sent.
	std::vector<int> chasedTo(Song& song, int64_t position, int number)
	{
		run(song.client, "midi.capture", {{"start", true}});
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", 64}});
		captured(song.client);
		run(song.client, "transport.locate", {{"position", position}});
		run(song.client, "audio.render", {{"frames", 64}});
		return controllerValues(song.client, number);
	}
}

TEST_CASE("unmuting a MIDI track where its controller lane has a new value sends that value after what its mute kept",
	"[integration]")
{
	// A mute lane mutes from 1000 to 1600; a CC 7 lane steps to 64 at 1200, into the mute, and to 127 at 1600.
	const int blockSize = GENERATE(64, 100, 333); // 1600 on a block boundary or inside a block
	const int64_t start = GENERATE(0, 1300);      // playback starts before the mute or inside it
	INFO("block size " << blockSize << ", start " << start);
	Song song(blockSize);
	const auto lane = [&song](const Json& target, const Json& points)
	{
		const ObjectId id =
			idOf(run(song.client, "automationLane.add", {{"track", song.midi}, {"target", target}}), "lane");
		run(song.client, "automationPoint.add", {{"lane", id}, {"points", points}});
	};
	lane({{"type", "mute"}},
		{{{"position", 0}, {"value", 0.0}}, {{"position", ticks(1000)}, {"value", 1.0}},
			{{"position", ticks(1600)}, {"value", 0.0}}});
	lane({{"type", "controller"}, {"number", 7}},
		{{{"position", 0}, {"value", 0.0}, {"shape", "step"}},
			{{"position", ticks(1200)}, {"value", 0.5}, {"shape", "step"}},
			{{"position", ticks(1600)}, {"value", 1.0}, {"shape", "step"}}});
	run(song.client, "midi.capture", {{"start", true}});
	if (start > 0)
		run(song.client, "transport.locate", {{"position", start}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 2000 - start}});

	// The lane's value where it unmutes is the latest: whatever the mute kept goes out before it. Positions are the
	// device's frames, which start with playback.
	std::vector<Played> volumes;
	for (const Played& played : captured(song.client))
		if (played.bytes.size() == 3 && played.bytes[0] == 0xB0 && played.bytes[1] == 7)
			volumes.push_back(played);
	REQUIRE(!volumes.empty());
	CHECK(volumes.back() == Played{1600 - start, {0xB0, 7, 127}});
	CHECK(std::none_of(volumes.begin(), volumes.end(),
		[start](const Played& played) { return played.position + start > 1000 && played.position + start < 1600; }));
}

TEST_CASE("a project loaded in place of another doesn't get what the old one's MIDI track mute kept, nor its pedals",
	"[integration]")
{
	// The old project's MIDI track presses the sustain pedal at 100; muted by its button at 512, which releases the
	// pedal, it keeps the pedal and CC 1 at 1000 for unmuting. The loaded project has the same tracks, so its MIDI
	// track has the same channel id, without these events.
	const bool muted = GENERATE(false, true);
	INFO((muted ? "muted" : "not muted"));
	const gnubase::test::TempDir dir;
	Song song(64);
	const ObjectId channel = channelOf(song.client, song.midi);
	const std::string file = (dir.path() / "next.dawproject").u8string();
	run(song.client, "project.save", {{"path", file}});
	song.addControllers(1,
		{{{"position", ticks(100)}, {"number", 64}, {"value", 1.0}},
			{{"position", ticks(1000)}, {"number", 1}, {"value", 1.0}}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 512}});
	if (muted)
	{
		run(song.client, "channel.set", {{"channel", channel}, {"mute", true}});
		run(song.client, "audio.render", {{"frames", 640}});
	}
	CHECK(controllerValues(song.client, 64) == (muted ? std::vector<int>{127, 0} : std::vector<int>{127}));

	run(song.client, "project.load", {{"path", file}});
	REQUIRE(channelOf(song.client, song.midi) == channel);
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 128}});
	run(song.client, "channel.set", {{"channel", channel}, {"mute", true}});
	run(song.client, "audio.render", {{"frames", 128}});
	run(song.client, "channel.set", {{"channel", channel}, {"mute", false}});
	run(song.client, "audio.render", {{"frames", 128}});
	const auto oldValue = [](const Played& played)
	{ return played.bytes.size() == 3 && played.bytes[0] == 0xB0 && (played.bytes[1] == 64 || played.bytes[1] == 1); };
	std::vector<Played> played = captured(song.client);
	// The pedal the old track held down goes up once the next project plays, as a mute releases it: the instrument
	// may be the same.
	if (!muted)
	{
		REQUIRE(!played.empty());
		CHECK(played.front().bytes == std::vector<int>{0xB0, 64, 0});
		played.erase(played.begin());
	}
	CHECK(std::none_of(played.begin(), played.end(), oldValue));
}

TEST_CASE("a MIDI track heard again forgets a value that its MIDI input sent into its mute, of a kind the chase sends",
	"[integration]")
{
	const int blockSize = GENERATE(17, 64);
	CAPTURE(blockSize);
	Song song(blockSize);
	const ObjectId channel = channelOf(song.client, song.midi);
	// The part's CC 7 at 127 where it starts, which the chase sends after the channel's MIDI volume.
	song.addControllers(1, {{{"position", 0}, {"number", 7}, {"value", 1.0}}});
	run(song.client, "channel.set", {{"channel", channel}, {"midiVolume", 50}, {"mute", true}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 256}});
	run(song.client, "transport.locate", {{"position", 2000}}); // a move while it is muted
	run(song.client, "audio.render", {{"frames", 64}});
	// Into the mute from its MIDI input: CC 7, which the chase sends, and CC 11, which only the mute keeps.
	run(song.client, "midi.inject",
		{{"channel", channel},
			{"messages",
				{{{"position", 0}, {"bytes", {0xB0, 7, 100}}}, {{"position", 0}, {"bytes", {0xB0, 11, 90}}}}}});
	CHECK(controllersPlayed(song.client, false).empty());
	run(song.client, "channel.set", {{"channel", channel}, {"mute", false}});
	CHECK(controllersPlayed(song.client, false) == ControllerBytes{{0xB0, 7, 50}, {0xB0, 11, 90}, {0xB0, 7, 127}});
}

TEST_CASE(
	"a locate chases the pedals by time across an instrument track and the MIDI tracks routed to it", "[integration]")
{
	const int blockSize = GENERATE(64, 333);
	// Where the latest sustain pedal event before 4000 is, and what it is: the instrument track's own part (0) or the
	// MIDI track's (1).
	const int variant = GENERATE(0, 1, 2);
	INFO("block size " << blockSize << ", variant " << variant);
	Song song(blockSize);
	const auto pedal = [&song](int part, int64_t position, double value)
	{ song.addControllers(part, {{{"position", ticks(position)}, {"number", 64}, {"value", value}}}); };
	int expected = 127;
	if (variant == 0) // the instrument track's pedal goes down and up, the MIDI track's down later
	{
		pedal(0, 1000, 1.0);
		pedal(0, 2000, 0.0);
		pedal(1, 3000, 1.0);
	}
	else if (variant == 1) // the reverse
	{
		pedal(1, 1000, 1.0);
		pedal(1, 2000, 0.0);
		pedal(0, 3000, 1.0);
	}
	else // the MIDI track's pedal goes up after the instrument track's went down
	{
		pedal(0, 1000, 1.0);
		pedal(1, 3000, 0.0);
		expected = 0;
	}
	CHECK(chasedTo(song, 4000, 64) == std::vector<int>{expected});
}

TEST_CASE("a pedal event at the position a locate lands on keeps another MIDI track's older one from being chased",
	"[integration]")
{
	Song song(64);
	const int other = song.addMidiTrack().first;
	song.addControllers(1, {{{"position", ticks(1000)}, {"number", 64}, {"value", 1.0}}});
	song.addControllers(other, {{{"position", ticks(4000)}, {"number", 64}, {"value", 0.0}}});
	CHECK(chasedTo(song, 4000, 64) == std::vector<int>{0});
}

TEST_CASE("a locate chases a MIDI track whose mute lane doesn't mute where it lands by time with its instrument track",
	"[integration]")
{
	Song song(64);
	song.addControllers(0, {{{"position", ticks(1000)}, {"number", 7}, {"value", 0.25}}}); // older
	song.addControllers(1, {{{"position", ticks(2000)}, {"number", 7}, {"value", 1.0}}});
	const ObjectId lane =
		idOf(run(song.client, "automationLane.add", {{"track", song.midi}, {"target", {{"type", "mute"}}}}), "lane");
	run(song.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}}, {{"position", ticks(6000)}, {"value", 1.0}}}}});
	CHECK(chasedTo(song, 4000, 7) == std::vector<int>{127});
}

TEST_CASE("playback that starts after registered and assignable controllers chases them by number, as their four "
		  "control changes",
	"[integration]")
{
	// #2331: a Pitch Bend Sensitivity (registered parameter 0) at the song's start and an assignable parameter later;
	// playback that starts after them chases each by number, sent as its four control changes, so the instrument's
	// bend range is what the event set, not its default.
	const int blockSize = GENERATE(64, 333);
	INFO("block size " << blockSize);
	Song song(blockSize);
	song.addControllers(1,
		{{{"position", 0}, {"type", "registered"}, {"number", 0}, {"value", 0.5}},
			{{"position", ticks(100)}, {"type", "assignable"}, {"number", (2 * 128) + 3}, {"value", 1.0}}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.locate", {{"position", ticks(2000)}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 64}});
	// In time order of their last event before the position: registered 0 with data entry 8192 (0.5 of 14 bits), then
	// assignable 259 with 16383 (all of them); a data entry or parameter number alone would set another parameter.
	ControllerBytes parameters;
	for (const std::vector<int>& message : controllersPlayed(song.client, false))
		if (const int number = message[1];
			number == 101 || number == 100 || number == 99 || number == 98 || number == 6 || number == 38)
			parameters.push_back(message);
	CHECK(parameters ==
		ControllerBytes{{0xB0, 101, 0}, {0xB0, 100, 0}, {0xB0, 6, 64}, {0xB0, 38, 0}, {0xB0, 99, 2}, {0xB0, 98, 3},
			{0xB0, 6, 127}, {0xB0, 38, 127}});
}

TEST_CASE("what a MIDI track's mute dropped before a locate doesn't reach its instrument after it", "[integration]")
{
	const bool stopped = GENERATE(false, true); // located while playing, or stopped and started again
	INFO((stopped ? "stopped" : "playing"));
	Song song(64);
	// Sustain down at 2000 and up at 8000; a mute lane from 3000 to 4000 releases it and keeps it down for unmuting.
	song.addControllers(1,
		{{{"position", ticks(2000)}, {"number", 64}, {"value", 1.0}},
			{{"position", ticks(8000)}, {"number", 64}, {"value", 0.0}}});
	const ObjectId lane =
		idOf(run(song.client, "automationLane.add", {{"track", song.midi}, {"target", {{"type", "mute"}}}}), "lane");
	run(song.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}}, {{"position", ticks(3000)}, {"value", 1.0}},
					{{"position", ticks(4000)}, {"value", 0.0}}}}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 3520}});
	CHECK(controllerValues(song.client, 64) == std::vector<int>{127, 0});
	// Before 2000 the track has no pedal down: neither the unmute at 1000 nor anything else presses it.
	if (stopped)
	{
		run(song.client, "transport.stop");
		run(song.client, "audio.render", {{"frames", 64}});
	}
	run(song.client, "transport.locate", {{"position", 1000}});
	run(song.client, "audio.render", {{"frames", 64}});
	if (stopped)
	{
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", 64}});
	}
	run(song.client, "audio.render", {{"frames", 768}});
	CHECK(controllerValues(song.client, 64).empty());
}

TEST_CASE("what a MIDI track's mute dropped before a cycle jump or a start doesn't reach its instrument after it",
	"[integration]")
{
	// Sustain down at 2000 and up at 8000; a mute lane from 3000 to 4000 releases it and keeps it down for unmuting.
	// A cycle from 1000 to 3600 jumps out of the mute to where the track has no pedal down; a stop at 3520 and a start
	// there, without a locate, start inside the mute.
	const bool cycle = GENERATE(true, false);
	INFO((cycle ? "cycle jump" : "start"));
	Song song(64);
	song.addControllers(1,
		{{{"position", ticks(2000)}, {"number", 64}, {"value", 1.0}},
			{{"position", ticks(8000)}, {"number", 64}, {"value", 0.0}}});
	const ObjectId lane =
		idOf(run(song.client, "automationLane.add", {{"track", song.midi}, {"target", {{"type", "mute"}}}}), "lane");
	run(song.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}}, {{"position", ticks(3000)}, {"value", 1.0}},
					{{"position", ticks(4000)}, {"value", 0.0}}}}});
	if (cycle)
		run(song.client, "transport.set", {{"left", 1000}, {"right", 3600}, {"cycle", true}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 3520}});
	CHECK(controllerValues(song.client, 64) == std::vector<int>{127, 0});
	if (cycle)
	{
		// From 1000 on, past the unmute at the jump, to 1900: nothing presses the pedal.
		run(song.client, "audio.render", {{"frames", 980}});
		CHECK(controllerValues(song.client, 64).empty());
		return;
	}
	run(song.client, "transport.stop");
	run(song.client, "audio.render", {{"frames", 64}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 640}}); // past the unmute at 4000
	// The pedal goes down once where the track has it down: what the mute kept before the start doesn't press it again.
	const std::vector<int> values = controllerValues(song.client, 64);
	CHECK(std::count(values.begin(), values.end(), 127) == 1);
	CHECK(std::count(values.begin(), values.end(), 0) == 0);
}

namespace
{
	// The controllers that hold a sound: every pedal that holds notes, modulation and pitch bend, away from rest at
	// 1000 and back at 3000.
	Json heldControls()
	{
		Json events = Json::array();
		for (const bool down : {true, false})
		{
			const int64_t position = ticks(down ? 1000 : 3000);
			for (const int number : {64, 66, 69, 1})
				events.push_back({{"position", position}, {"number", number}, {"value", down ? 1.0 : 0.0}});
			events.push_back({{"position", position}, {"type", "pitchBend"}, {"value", down ? 0.75 : 0.5}});
		}
		return events;
	}

	// What puts them back to rest at a frame.
	std::vector<Played> controlsReset(int64_t frame)
	{
		return {{frame, {0xB0, 64, 0}}, {frame, {0xB0, 66, 0}}, {frame, {0xB0, 69, 0}}, {frame, {0xB0, 1, 0}},
			{frame, {0xE0, 0, 64}}};
	}
}

TEST_CASE("a cycle jump, a locate and a stop put the pedals, modulation and pitch bend that playback left back to rest",
	"[integration]")
{
	const int blockSize = GENERATE(64, 333);
	const int part = GENERATE(0, 1); // the instrument track's, or that of the MIDI track routed to it
	const bool never = GENERATE(false, true);
	INFO("block size " << blockSize << ", part " << part << (never ? ", never reset" : ""));
	Song song(blockSize);
	song.addControllers(part, heldControls());
	if (never)
		run(song.client, "settings.set", {{"key", "midi.neverResetChasedControllers"}, {"value", true}});
	const auto expected = [never](int64_t frame) { return never ? std::vector<Played>{} : controlsReset(frame); };
	run(song.client, "midi.capture", {{"start", true}});
	SECTION("a cycle jump before their release")
	{
		run(song.client, "transport.set", {{"left", 0}, {"right", 2000}, {"cycle", true}});
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", 1500}});
		CHECK(capturedMessages(song.client).size() == 5);
		run(song.client, "audio.render", {{"frames", 1000}});
		CHECK(capturedMessages(song.client) == expected(2000));
	}
	SECTION("a locate while playing")
	{
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", 1500}});
		CHECK(capturedMessages(song.client).size() == 5);
		run(song.client, "transport.locate", {{"position", 100}});
		run(song.client, "audio.render", {{"frames", 500}});
		CHECK(capturedMessages(song.client) == expected(1500));
	}
	SECTION("a locate while stopped")
	{
		run(song.client, "audio.render", {{"frames", 100}}); // at the start
		run(song.client, "transport.locate", {{"position", 1500}});
		run(song.client, "audio.render", {{"frames", 100}});
		CHECK(capturedMessages(song.client).size() == 5); // chased there
		run(song.client, "transport.locate", {{"position", 100}});
		run(song.client, "audio.render", {{"frames", 100}});
		CHECK(capturedMessages(song.client) == expected(200));
	}
	SECTION("a stop")
	{
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", 1500}});
		CHECK(capturedMessages(song.client).size() == 5);
		run(song.client, "transport.stop");
		run(song.client, "audio.render", {{"frames", 500}});
		CHECK(capturedMessages(song.client) == expected(1500));
		// Playback that goes on from there chases them again.
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", 64}});
		CHECK(capturedMessages(song.client).size() == 5);
	}
}

TEST_CASE("a pedal goes up at a jump in a full block, and what doesn't fit goes back to rest in the next one", "[unit]")
{
	using gnubase::engine::graph::ProcessEvent;
	const auto event = [](ProcessEvent::Type type, uint8_t key, uint32_t value, uint32_t offset)
	{
		ProcessEvent made;
		made.type = type;
		made.key = key;
		made.value = value;
		made.offset = offset;
		return made;
	};
	ControlReset reset;
	const ControlBits live{};
	const graph::TransportSegment segment{0, 64, 0, false};
	graph::TransportBlock transport;
	transport.playing = true;
	transport.segments = &segment;
	transport.segmentCount = 1;
	graph::EventBuffer events(3);
	events.add(event(ProcessEvent::Type::Controller, 64, 0xFFFFFFFFU, 10));
	events.add(event(ProcessEvent::Type::PitchBend, 0, 0xFFFFFFFFU, 10));
	reset.follow(events, transport, live, false);
	CHECK(reset.resets().empty());

	transport.playing = false; // a stop, in a block that notes fill
	events.clear();
	for (uint8_t key = 60; key < 63; ++key)
		events.add(event(ProcessEvent::Type::NoteOn, key, 0, 0));
	reset.follow(events, transport, live, false);
	CHECK(reset.resets().size() == 2);
	reset.addTo(events);
	REQUIRE(events.size() == 3);
	CHECK(events[0].type == ProcessEvent::Type::Controller);
	CHECK(events[0].key == 64);
	CHECK(events[0].value == 0);

	events.clear();
	reset.follow(events, transport, live, false);
	reset.addTo(events);
	REQUIRE(events.size() == 1);
	CHECK(events[0].type == ProcessEvent::Type::PitchBend);
	CHECK(events[0].value == 0x80000000U);
	events.clear();
	reset.follow(events, transport, live, false);
	CHECK(reset.resets().empty());
}

TEST_CASE("a jump leaves the controls its chase sets, and those that MIDI input holds", "[integration]")
{
	const int part = GENERATE(0, 1);
	CAPTURE(part);
	Song song(64);
	SECTION("the chase sets them")
	{
		song.addControllers(part, heldControls());
		run(song.client, "midi.capture", {{"start", true}});
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", 1500}});
		capturedMessages(song.client);
		run(song.client, "transport.locate", {{"position", 2000}});
		run(song.client, "audio.render", {{"frames", 64}});
		const std::vector<int> pedal = controllerValues(song.client, 64);
		CHECK(pedal == std::vector<int>{127});
	}
	SECTION("MIDI input holds them")
	{
		const ObjectId channel = channelOf(song.client, part == 0 ? song.instrument : song.midi);
		run(song.client, "midi.capture", {{"start", true}});
		run(song.client, "transport.play");
		run(song.client, "midi.inject",
			{{"channel", channel},
				{"messages",
					{{{"position", 0}, {"bytes", {0xB0, 64, 127}}}, {{"position", 0}, {"bytes", {0xB0, 1, 100}}}}}});
		run(song.client, "audio.render", {{"frames", 1024}});
		CHECK(capturedMessages(song.client).size() == 2);
		run(song.client, "transport.locate", {{"position", 100}});
		run(song.client, "audio.render", {{"frames", 64}});
		run(song.client, "transport.stop");
		run(song.client, "audio.render", {{"frames", 64}});
		CHECK(capturedMessages(song.client).empty());
	}
}

TEST_CASE("a mute after a jump or a stop doesn't bring back the pedal it released", "[integration]")
{
	const bool stop = GENERATE(false, true);
	const bool mutedBefore = GENERATE(false, true); // while the pedal goes down, so that the mute keeps it
	INFO((stop ? "stop" : "locate") << (mutedBefore ? ", muted before" : ""));
	Song song(64);
	song.addControllers(1, heldControls());
	const ObjectId channel = channelOf(song.client, song.midi);
	const auto mute = [&song, channel](bool on)
	{
		run(song.client, "channel.set", {{"channel", channel}, {"mute", on}});
		run(song.client, "audio.render", {{"frames", 64}});
	};
	run(song.client, "audio.render", {{"frames", 64}});
	run(song.client, "transport.play");
	if (mutedBefore)
		mute(true);
	run(song.client, "audio.render", {{"frames", 1536}});
	if (stop)
		run(song.client, "transport.stop");
	else
		run(song.client, "transport.locate", {{"position", 100}});
	run(song.client, "audio.render", {{"frames", 64}});
	run(song.client, "midi.capture", {{"start", true}});
	if (!mutedBefore)
		mute(true);
	mute(false);
	CHECK(capturedMessages(song.client).empty());
}

TEST_CASE(
	"soloing another track or disabling a MIDI track ends its notes and releases its pedals at once", "[integration]")
{
	const int blockSize = GENERATE(64, 333);
	const bool solo = GENERATE(false, true);
	const bool released = GENERATE(false, true); // the part releases the pedal while the track is silent
	INFO("block size " << blockSize << (solo ? ", solo" : ", disabled") << (released ? ", released meanwhile" : ""));
	Song song(blockSize);
	const auto [part, other] = song.addMidiTrack();
	song.add(1, {400, 3000, 64});
	song.add(part, {400, 3000, 67});
	song.addControllers(1,
		{{{"position", ticks(100)}, {"number", 64}, {"value", 1.0}},
			{{"position", ticks(released ? 1300 : 6000)}, {"number", 64}, {"value", 0.0}}});
	const auto silence = [&song, solo, track = other](bool on)
	{
		if (solo)
			run(song.client, "channel.set", {{"channel", channelOf(song.client, track)}, {"solo", on}});
		else
			run(song.client, "track.set", {{"track", song.midi}, {"enabled", !on}});
	};
	run(song.client, "audio.render", {{"frames", 1}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 1000}});
	const std::vector<Played> before = captured(song.client);
	REQUIRE(before.size() == 3);
	const int64_t start = before[0].position - 100;
	silence(true);
	run(song.client, "audio.render", {{"frames", 600}});
	CHECK(captured(song.client) == std::vector<Played>{{start + 1000, {0x80, 64, 0}}, {start + 1000, {0xB0, 64, 0}}});
	silence(false);
	run(song.client, "audio.render", {{"frames", 1000}});
	CHECK(captured(song.client) == std::vector<Played>{{start + 1600, {0xB0, 64, released ? 0 : 127}}});
}

TEST_CASE("a stop leaves modulation where the track's automation has it", "[integration]")
{
	Song song(64);
	const ObjectId lane = idOf(run(song.client, "automationLane.add",
								   {{"track", song.midi}, {"target", {{"type", "controller"}, {"number", 1}}}}),
		"lane");
	run(song.client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}}}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 640}});
	run(song.client, "transport.stop");
	run(song.client, "audio.render", {{"frames", 640}});
	const std::vector<int> values = controllerValues(song.client, 1);
	REQUIRE(!values.empty());
	CHECK(std::count(values.begin(), values.end(), 127) == static_cast<std::ptrdiff_t>(values.size()));
}

namespace
{
	// The values of a controller that the instrument on a channel got since the last call.
	std::vector<int> controllerValuesAt(Client& client, ObjectId channel, int number)
	{
		std::vector<int> values;
		const Json capture = run(client, "midi.capture");
		for (const Json& message : capture.at("captured"))
			if (const auto bytes = message.at("bytes").get<std::vector<int>>();
				message.at("channel") == channel && bytes.at(0) == 0xB0 && bytes.at(1) == number)
				values.push_back(bytes.at(2));
		return values;
	}
}

TEST_CASE("a routed MIDI track's sends to another instrument get its chase once", "[integration]")
{
	const bool pre = GENERATE(false, true);
	const bool modified = GENERATE(false, true); // then Pre sends play what a sequencer without the modifiers plays
	INFO((pre ? "pre" : "post") << (modified ? ", with modifiers" : ""));
	Song song(64);
	const ObjectId other = song.addMidiTrack().second;
	const ObjectId target =
		channelOf(song.client, idOf(run(song.client, "track.add", {{"type", "instrument"}}), "track"));
	run(song.client, "channel.set", {{"channel", target}, {"instrument", "noteProbe"}});
	run(song.client, "channel.set",
		{{"channel", channelOf(song.client, song.midi)}, {"modifiers", {{"transpose", modified ? 12 : 0}}},
			{"midiSends", {{"pre", pre}, {"slots", {{{"effect", "transformer"}, {"output", target}}}}}}});
	song.addControllers(1,
		{{{"position", ticks(1000)}, {"number", 64}, {"value", 1.0}},
			{{"position", ticks(9000)}, {"number", 64}, {"value", 0.0}}});
	run(song.client, "audio.render", {{"frames", 64}});
	run(song.client, "midi.capture", {{"start", true}});
	const auto render = [&song](int64_t frames) { run(song.client, "audio.render", {{"frames", frames}}); };
	SECTION("a cycle jump")
	{
		run(song.client, "transport.set", {{"left", 2000}, {"right", 4000}, {"cycle", true}});
		run(song.client, "transport.play");
		render(3000);
		CHECK(controllerValuesAt(song.client, target, 64) == std::vector<int>{127});
		render(2000);
		CHECK(controllerValuesAt(song.client, target, 64) == std::vector<int>{127});
	}
	SECTION("heard again after a solo")
	{
		run(song.client, "transport.play");
		render(3000);
		CHECK(controllerValuesAt(song.client, target, 64) == std::vector<int>{127});
		run(song.client, "channel.set", {{"channel", channelOf(song.client, other)}, {"solo", true}});
		render(640);
		controllerValuesAt(song.client, target, 64);
		run(song.client, "channel.set", {{"channel", channelOf(song.client, other)}, {"solo", false}});
		render(640);
		CHECK(controllerValuesAt(song.client, target, 64) == std::vector<int>{127});
	}
}

namespace
{
	// The song's MIDI track and others with MIDI sends to a second instrument track, whose own part is part 2.
	struct SendSong
	{
		explicit SendSong(int blockSize) : song(blockSize)
		{
			targetTrack = idOf(run(song.client, "track.add", {{"type", "instrument"}}), "track");
			target = channelOf(song.client, targetTrack);
			run(song.client, "channel.set", {{"channel", target}, {"instrument", "noteProbe"}});
			targetPart = idOf(
				run(song.client, "midiPart.add", {{"track", targetTrack}, {"position", 0}, {"length", ticks(48000)}}),
				"part");
			send(song.midi);
		}

		void send(ObjectId track, const Json& slot = Json::object())
		{
			Json sent = {{"effect", "transformer"}, {"output", target}};
			sent.update(slot);
			run(song.client, "channel.set",
				{{"channel", channelOf(song.client, track)}, {"midiSends", {{"slots", {sent}}}}});
		}

		// A note and a pedal in the target's own part.
		void addToTarget(int64_t start, int64_t end)
		{
			run(song.client, "note.add",
				{{"part", targetPart},
					{"notes",
						{{{"position", ticks(start)}, {"length", ticks(end - start)}, {"pitch", 64},
							{"velocity", 0.8}}}}});
			run(song.client, "controller.add", {{"part", targetPart}, {"controllers", pedal(start, end)}});
		}

		static Json pedal(int64_t down, int64_t up)
		{
			return {{{"position", ticks(down)}, {"number", 64}, {"value", 1.0}},
				{{"position", ticks(up)}, {"number", 64}, {"value", 0.0}}};
		}

		void mute(ObjectId track, bool on = true)
		{
			run(song.client, "channel.set", {{"channel", channelOf(song.client, track)}, {"mute", on}});
		}

		// Mutes a track by its automation from a position on, until another one if given.
		void muteFrom(ObjectId track, int64_t position, int64_t until = 0)
		{
			const ObjectId lane = idOf(
				run(song.client, "automationLane.add", {{"track", track}, {"target", {{"type", "mute"}}}}), "lane");
			Json points = {{{"position", 0}, {"value", 0}, {"shape", "step"}},
				{{"position", ticks(position)}, {"value", 1}, {"shape", "step"}}};
			if (until > 0)
				points.push_back({{"position", ticks(until)}, {"value", 0}});
			run(song.client, "automationPoint.add", {{"lane", lane}, {"points", points}});
			run(song.client, "automationLane.set", {{"lane", lane}, {"read", true}});
		}

		void start()
		{
			run(song.client, "audio.render", {{"frames", 1}});
			run(song.client, "midi.capture", {{"start", true}});
			run(song.client, "transport.play");
			origin = 1;
		}

		// Renders frames and returns what the target got meanwhile, by the frames since start.
		std::vector<Played> render(int64_t frames)
		{
			run(song.client, "audio.render", {{"frames", frames}});
			std::vector<Played> played;
			const Json capture = run(song.client, "midi.capture");
			for (const Json& message : capture.at("captured"))
				if (message.at("channel") == target)
				{
					Played event{
						message.at("position").get<int64_t>() - origin, message.at("bytes").get<std::vector<int>>()};
					if ((event.bytes.at(0) & 0xF0) == 0x90)
						event.bytes.resize(2);
					played.push_back(event);
				}
			return played;
		}

		Song song;
		ObjectId targetTrack = 0;
		ObjectId target = 0;
		ObjectId targetPart = 0;
		int64_t origin = 0;
	};

	std::vector<int> noteOff()
	{
		return {0x80, 64, 0};
	}

	std::vector<int> pedalUp()
	{
		return {0xB0, 64, 0};
	}

	std::vector<int> pedalDown()
	{
		return {0xB0, 64, 127};
	}
}

TEST_CASE("silencing a MIDI track ends the notes and releases the pedals its MIDI send holds on another instrument",
	"[integration]")
{
	const int blockSize = GENERATE(64, 333);
	const std::string by = GENERATE("mute", "solo", "disable");
	const bool pre = GENERATE(false, true);
	const bool released = GENERATE(false, true); // the part releases the pedal while the track is silent
	INFO("block size " << blockSize << ", " << by << (pre ? ", pre" : "") << (released ? ", released meanwhile" : ""));
	SendSong sends(blockSize);
	Song& song = sends.song;
	const ObjectId other = song.addMidiTrack().second;
	run(song.client, "channel.set",
		{{"channel", channelOf(song.client, song.midi)}, {"modifiers", {{"transpose", 12}}},
			{"midiSends", {{"pre", pre}}}});
	song.add(1, {400, 3000, pre ? 64 : 52});
	song.addControllers(1, SendSong::pedal(100, released ? 1300 : 6000));
	const auto silence = [&](bool on)
	{
		if (by == "mute")
			sends.mute(song.midi, on);
		else if (by == "solo")
			run(song.client, "channel.set", {{"channel", channelOf(song.client, other)}, {"solo", on}});
		else
			run(song.client, "track.set", {{"track", song.midi}, {"enabled", !on}});
	};
	sends.start();
	CHECK(sends.render(1000) == std::vector<Played>{{100, pedalDown()}, {400, {0x90, 64}}});
	silence(true);
	CHECK(sends.render(600) == std::vector<Played>{{1000, noteOff()}, {1000, pedalUp()}});
	silence(false);
	CHECK(sends.render(1000) == std::vector<Played>{{1600, released ? pedalUp() : pedalDown()}});
}

TEST_CASE("silencing a MIDI track keeps what others hold on the instrument its MIDI send plays to", "[integration]")
{
	const int blockSize = GENERATE(64, 1000);
	const bool own = GENERATE(false, true); // the target's own part holds the note and the pedal, else another send
	INFO("block size " << blockSize << (own ? ", own part" : ", another send"));
	SendSong sends(blockSize);
	Song& song = sends.song;
	const auto [part, other] = song.addMidiTrack();
	song.add(1, {400, 5000, 64});
	song.addControllers(1, SendSong::pedal(400, 5000));
	if (own)
	{
		sends.addToTarget(500, 1950);
	}
	else
	{
		sends.send(other);
		song.add(part, {500, 1950, 64});
		song.addControllers(part, SendSong::pedal(500, 1950));
	}
	SECTION("until those end")
	{
		sends.muteFrom(song.midi, 1900);
		sends.start();
		CHECK(sends.render(1000).size() == 4);
		CHECK(sends.render(3000) == std::vector<Played>{{1950, noteOff()}, {1950, pedalUp()}});
	}
	SECTION("not after those ended")
	{
		sends.muteFrom(song.midi, 1975);
		sends.start();
		CHECK(sends.render(1000).size() == 4);
		CHECK(sends.render(3000) ==
			std::vector<Played>{{1950, noteOff()}, {1950, pedalUp()}, {1975, noteOff()}, {1975, pedalUp()}});
	}
}

TEST_CASE("a MIDI track heard again doesn't release the pedal that others hold on the instrument its send plays to",
	"[integration]")
{
	const int blockSize = GENERATE(64, 333);
	const std::string by = GENERATE("mute", "mute automation", "solo", "disable");
	const bool own = GENERATE(false, true);     // the target's own part holds the pedal, else another send
	const bool located = GENERATE(false, true); // playback jumps while the track is silent
	INFO("block size " << blockSize << ", " << by << (own ? ", own part" : ", another send")
					   << (located ? ", located" : ""));
	if (by == "mute automation" && located)
		return; // its times are the project's
	SendSong sends(blockSize);
	Song& song = sends.song;
	const auto added = song.addMidiTrack();
	const int part = added.first;
	const ObjectId other = added.second;
	sends.send(other); // so that the target is heard while the other track is soloed
	song.addControllers(1, SendSong::pedal(100, 1300));
	if (own)
		run(song.client, "controller.add", {{"part", sends.targetPart}, {"controllers", SendSong::pedal(1400, 5000)}});
	else
		song.addControllers(part, SendSong::pedal(1400, 5000));
	if (by == "mute automation")
		sends.muteFrom(song.midi, 1000, 1600);
	const auto silence = [&](bool on)
	{
		if (by == "mute")
			sends.mute(song.midi, on);
		else if (by == "solo")
			run(song.client, "channel.set", {{"channel", channelOf(song.client, other)}, {"solo", on}});
		else if (by == "disable")
			run(song.client, "track.set", {{"track", song.midi}, {"enabled", !on}});
	};
	sends.start();
	CHECK(sends.render(1000) == std::vector<Played>{{100, pedalDown()}});
	silence(true);
	std::vector<Played> silent = sends.render(200);
	REQUIRE(silent == std::vector<Played>{{1000, pedalUp()}});
	if (located)
		run(song.client, "transport.locate", {{"position", 1450}});
	silent = sends.render(400);
	REQUIRE(silent.size() == 1);
	CHECK(silent.front().bytes == pedalDown());
	silence(false);
	CHECK(sends.render(1000).empty());
	// The one that holds it still releases it.
	const std::vector<Played> after = sends.render(3000);
	REQUIRE(after.size() == 1);
	CHECK(after.front().bytes == pedalUp());
}

TEST_CASE("a pedal pressed less than half doesn't keep a silenced MIDI send's pedal down", "[integration]")
{
	const bool own = GENERATE(false, true); // the target's own part presses it, else another send
	const int pressed = GENERATE(30, 63, 64);
	INFO("pressed to " << pressed << (own ? ", own part" : ", another send"));
	SendSong sends(64);
	Song& song = sends.song;
	const auto [part, other] = song.addMidiTrack();
	const Json half = {{{"position", ticks(400)}, {"number", 64}, {"value", pressed / 127.0}}};
	if (own)
	{
		run(song.client, "controller.add", {{"part", sends.targetPart}, {"controllers", half}});
	}
	else
	{
		sends.send(other);
		song.addControllers(part, half);
	}
	song.addControllers(1, SendSong::pedal(700, 5000));
	sends.start();
	CHECK(sends.render(1000) == std::vector<Played>{{400, {0xB0, 64, pressed}}, {700, pedalDown()}});
	sends.mute(song.midi);
	const std::vector<Played> played = sends.render(1000);
	if (pressed < 64)
		CHECK(played == std::vector<Played>{{1000, pedalUp()}});
	else
		CHECK(played.empty());
}

TEST_CASE("the last of two MIDI tracks silenced at once ends the note their sends share", "[integration]")
{
	SendSong sends(64);
	Song& song = sends.song;
	const auto [part, second] = song.addMidiTrack();
	const ObjectId third = song.addMidiTrack().second;
	sends.send(second);
	for (const int index : {1, part})
	{
		song.add(index, {400, 5000, 64});
		song.addControllers(index, SendSong::pedal(400, 5000));
	}
	sends.start();
	CHECK(sends.render(1000).size() == 4);
	run(song.client, "channel.set", {{"channel", channelOf(song.client, third)}, {"solo", true}});
	CHECK(sends.render(1000) == std::vector<Played>{{1000, noteOff()}, {1000, pedalUp()}});
}

TEST_CASE("a pedal that a jump put back to rest doesn't keep a silenced MIDI send's pedal down", "[integration]")
{
	const int blockSize = GENERATE(64, 700);
	CAPTURE(blockSize);
	SendSong sends(blockSize);
	Song& song = sends.song;
	run(song.client, "settings.set", {{"key", "midi.chaseControllers"}, {"value", false}});
	sends.addToTarget(1500, 5000);
	// The cycle jumps from 2000 to 1000, over the release of the target's own pedal.
	song.addControllers(1, SendSong::pedal(1100, 5000));
	run(song.client, "transport.set", {{"left", 1000}, {"right", 2000}, {"cycle", true}});
	sends.start();
	sends.render(2200); // jumped at 2000; the send's pedal is down since 2100
	sends.mute(song.midi);
	const std::vector<Played> played = sends.render(blockSize == 64 ? 64 : 200);
	REQUIRE(!played.empty());
	CHECK(played.front().bytes == pedalUp());
}

TEST_CASE("a muted MIDI track's send doesn't hold a note on an instrument that another send leaves", "[integration]")
{
	SendSong sends(64);
	Song& song = sends.song;
	const auto [part, other] = song.addMidiTrack();
	sends.send(other);
	song.add(1, {400, 5000, 64});
	song.add(part, {400, 5000, 64});
	sends.mute(song.midi);
	sends.start();
	CHECK(sends.render(1000) == std::vector<Played>{{400, {0x90, 64}}});
	const bool retargeted = GENERATE(false, true); // else switched off
	CAPTURE(retargeted);
	sends.send(other, retargeted ? Json{{"output", 0}} : Json{{"on", false}});
	CHECK(sends.render(1000) == std::vector<Played>{{1000, noteOff()}});
}

TEST_CASE("a stop and a jump leave nothing for a silenced MIDI send to end", "[integration]")
{
	SendSong sends(64);
	Song& song = sends.song;
	song.add(1, {400, 5000, 64});
	song.addControllers(1, SendSong::pedal(400, 5000));
	sends.start();
	sends.render(1024);
	const bool stop = GENERATE(false, true); // else a locate behind the note
	CAPTURE(stop);
	if (stop)
		run(song.client, "transport.stop");
	else
		run(song.client, "transport.locate", {{"position", 9000}});
	CHECK(sends.render(640) == std::vector<Played>{{1024, noteOff()}, {1024, pedalUp()}});
	sends.mute(song.midi);
	CHECK(sends.render(640).empty());
	sends.mute(song.midi, false);
	CHECK(sends.render(640).empty());
}

TEST_CASE("a silenced MIDI track's send gets the pedals that are down where playback jumped meanwhile", "[integration]")
{
	const bool mute = GENERATE(false, true); // else disabled
	CAPTURE(mute);
	SendSong sends(64);
	Song& song = sends.song;
	song.addControllers(1, SendSong::pedal(400, 1500));
	song.addControllers(1, SendSong::pedal(2000, 6000));
	const auto silence = [&](bool on)
	{
		if (mute)
			sends.mute(song.midi, on);
		else
			run(song.client, "track.set", {{"track", song.midi}, {"enabled", !on}});
	};
	const bool down = GENERATE(false, true); // where playback lands
	CAPTURE(down);
	sends.start();
	sends.render(1024);
	silence(true);
	CHECK(sends.render(640) == std::vector<Played>{{1024, pedalUp()}});
	run(song.client, "transport.locate", {{"position", down ? 3000 : 9000}});
	CHECK(sends.render(640).empty());
	silence(false);
	CHECK(sends.render(640) == std::vector<Played>{{2304, down ? pedalDown() : pedalUp()}});
}

TEST_CASE("a pedal held on a silenced MIDI track's input doesn't stay down where its send plays", "[integration]")
{
	SendSong sends(64);
	Song& song = sends.song;
	sends.addToTarget(1000, 5000);
	sends.start();
	run(song.client, "midi.inject",
		{{"channel", channelOf(song.client, song.midi)},
			{"messages", {{{"position", 0}, {"bytes", {0xB0, 64, 127}}}}}});
	CHECK(sends.render(512).size() == 1);
	sends.mute(song.midi);
	CHECK(sends.render(128) == std::vector<Played>{{512, pedalUp()}});
	CHECK(sends.render(1024).size() == 2); // the target's own note and pedal
	run(song.client, "transport.locate", {{"position", 100}});
	CHECK(sends.render(64) == std::vector<Played>{{1664, noteOff()}, {1664, pedalUp()}});
}

TEST_CASE("an instrument track's MIDI send plays on while the track is muted or soloed out", "[integration]")
{
	const bool mute = GENERATE(false, true); // else soloed out
	CAPTURE(mute);
	SendSong sends(64);
	Song& song = sends.song;
	sends.send(song.midi, {{"on", false}});
	sends.send(song.instrument);
	song.add(0, {400, 1500, 64});
	sends.start();
	CHECK(sends.render(1000) == std::vector<Played>{{400, {0x90, 64}}});
	run(song.client, "channel.set",
		{{"channel", mute ? channelOf(song.client, song.instrument) : sends.target}, {mute ? "mute" : "solo", true}});
	CHECK(sends.render(1000) == std::vector<Played>{{1500, noteOff()}});
}

TEST_CASE("silenced MIDI sends play the same for any number of processing threads", "[integration]")
{
	const auto played = [](int threads)
	{
		SendSong sends(256);
		Song& song = sends.song;
		run(song.client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
		sends.addToTarget(500, 1700);
		song.add(1, {400, 5000, 64});
		song.addControllers(1, SendSong::pedal(400, 5000));
		sends.muteFrom(song.midi, 1000);
		for (const int64_t at : {1000, 1300, 2100})
		{
			const auto [part, track] = song.addMidiTrack();
			sends.send(track);
			song.add(part, {450, 5000, 64});
			song.addControllers(part, SendSong::pedal(450, 5000));
			sends.muteFrom(track, at);
		}
		sends.start();
		return sends.render(4000);
	};
	const std::vector<Played> alone = played(1);
	REQUIRE(alone.size() >= 2);
	// The target's own release at 1700 goes through as ever; the last send's end comes at its mute.
	CHECK(alone.back() == Played{2100, pedalUp()});
	CHECK(played(4) == alone);
}

TEST_CASE(
	"a stop doesn't send a pedal lane again after a MIDI reset or with chased controllers never reset", "[integration]")
{
	const bool never = GENERATE(false, true); // else Reset on Stop
	const bool routed = GENERATE(false, true);
	const bool moves = GENERATE(false, true); // the cursor, in the block of the stop: only a MIDI reset keeps it up
	if (never && moves)
		return;
	INFO((never ? "never reset" : "reset on stop") << (routed ? ", routed" : "") << (moves ? ", moves" : ""));
	Song song(64);
	run(song.client, "settings.set",
		{{"key", never ? "midi.neverResetChasedControllers" : "midi.resetOnStop"}, {"value", true}});
	const ObjectId lane = idOf(
		run(song.client, "automationLane.add",
			{{"track", routed ? song.midi : song.instrument}, {"target", {{"type", "controller"}, {"number", 64}}}}),
		"lane");
	run(song.client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}}}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 640}});
	CHECK(controllerValues(song.client, 64) == std::vector<int>{127});
	run(song.client, "transport.stop");
	if (moves)
		run(song.client, "transport.locate", {{"position", 2000}});
	run(song.client, "audio.render", {{"frames", 640}});
	CHECK(controllerValues(song.client, 64).empty());
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 64}});
	CHECK(controllerValues(song.client, 64) == std::vector<int>{127});
}

TEST_CASE("a pedal held on a silent MIDI track's input doesn't keep another track's pedal down", "[integration]")
{
	const bool mute = GENERATE(false, true); // else disabled
	CAPTURE(mute);
	Song song(64);
	song.addControllers(0, heldControls());
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "midi.inject",
		{{"channel", channelOf(song.client, song.midi)},
			{"messages", {{{"position", 0}, {"bytes", {0xB0, 64, 127}}}}}});
	run(song.client, "audio.render", {{"frames", 512}});
	if (mute)
		run(song.client, "channel.set", {{"channel", channelOf(song.client, song.midi)}, {"mute", true}});
	else
		run(song.client, "track.set", {{"track", song.midi}, {"enabled", false}});
	run(song.client, "audio.render", {{"frames", 1024}});
	CHECK(controllerValues(song.client, 64) == std::vector<int>{127, 0, 127});
	run(song.client, "transport.locate", {{"position", 100}});
	run(song.client, "audio.render", {{"frames", 64}});
	CHECK(controllerValues(song.client, 64) == std::vector<int>{0});
}

TEST_CASE("a note that starts where another track's note of the same pitch ends sounds", "[integration]")
{
	const int blockSize = GENERATE(1, 64, 333);
	INFO("block size " << blockSize);
	Song song(blockSize);
	const int other = song.addMidiTrack().first;
	song.add(0, {100, 400, 60}); // the instrument track's own note, then a MIDI track's
	song.add(1, {400, 700, 60});
	song.add(1, {800, 1000, 62}); // a MIDI track's, then the instrument track's
	song.add(0, {1000, 1200, 62});
	song.add(1, {1300, 1500, 64}); // from one MIDI track to the other and back
	song.add(other, {1500, 1700, 64});
	song.add(1, {1700, 1900, 64});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 2000}});
	song.check(positions(0, 2000));
}

TEST_CASE("when a MIDI track leaves its instrument, only the notes it alone holds end", "[integration]")
{
	Song song(64);
	const auto [staying, stayingTrack] = song.addMidiTrack();
	song.add(0, {0, 20000, 60}); // the instrument track's own note
	song.add(1, {0, 20000, 64}); // both MIDI tracks hold 64
	song.add(1, {0, 20000, 67});
	song.add(staying, {0, 20000, 64});
	song.add(staying, {0, 20000, 69});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 500}});
	run(song.client, "channel.set", {{"channel", channelOf(song.client, song.midi)}, {"output", 0}}); // rerouted
	run(song.client, "audio.render", {{"frames", 500}});
	run(song.client, "track.remove", {{"track", stayingTrack}});
	run(song.client, "audio.render", {{"frames", 500}});
	run(song.client, "transport.stop");
	run(song.client, "audio.render", {{"frames", 100}});

	const std::vector<float> count = song.capture(0, 1600);
	const std::vector<float> pitches = song.capture(1, 1600);
	const auto heard = [&](size_t frame) { return std::make_pair(count[frame], pitches[frame]); };
	CHECK(heard(499) == std::make_pair(4.0f, 60.0f + 64 + 67 + 69));
	CHECK(heard(500) == std::make_pair(3.0f, 60.0f + 64 + 69));
	CHECK(heard(999) == std::make_pair(3.0f, 60.0f + 64 + 69));
	CHECK(heard(1000) == std::make_pair(1.0f, 60.0f));
	CHECK(heard(1499) == std::make_pair(1.0f, 60.0f));
	CHECK(heard(1500) == std::make_pair(0.0f, 0.0f));
}

TEST_CASE("stopping and locating end the sounding notes at once", "[integration]")
{
	Song song(64);
	song.add(0, {0, 20000, 60});
	song.add(1, {300, 20000, 64});
	song.add(1, {5000, 5100, 67});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 500}});
	run(song.client, "transport.stop");
	run(song.client, "audio.render", {{"frames", 200}});
	run(song.client, "transport.locate", {{"position", 4900}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 300}});
	run(song.client, "transport.locate", {{"position", 100}}); // while playing
	run(song.client, "audio.render", {{"frames", 300}});

	std::vector<int64_t> played = positions(0, 500);
	played.insert(played.end(), 200, -1);
	for (const int64_t position : positions(4900, 300))
		played.push_back(position);
	for (const int64_t position : positions(100, 300))
		played.push_back(position);
	song.check(played);
}

TEST_CASE("cycle playback ends notes at the right locator and plays the notes from the left one again", "[integration]")
{
	const int blockSize = GENERATE(1, 64, 100, 1024);
	INFO("block size " << blockSize);
	Song song(blockSize);
	song.add(0, {900, 1200, 60});  // across the left locator
	song.add(0, {1000, 1100, 62}); // at the left locator
	song.add(1, {1500, 2000, 64}); // across the right locator
	run(song.client, "transport.set", {{"left", 1000}, {"right", 1600}, {"cycle", true}});
	run(song.client, "transport.locate", {{"position", 800}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 3000}});
	song.check(positions(800, 3000, 1000, 1600));
}

TEST_CASE("locating into held notes chases them, unless the user setting turns it off", "[integration]")
{
	enum class Setting : uint8_t
	{
		Default,
		Off,
		OffInTheFile, // when the engine starts
		OffAndReset,
	};
	const Setting setting = GENERATE(Setting::Default, Setting::Off, Setting::OffInTheFile, Setting::OffAndReset);
	INFO("setting " << static_cast<int>(setting));
	const bool chase = setting == Setting::Default || setting == Setting::OffAndReset;
	const gnubase::test::TempDir folder;
	if (setting == Setting::OffInTheFile)
		std::ofstream(folder.path() / "settings.json", std::ios::binary)
			<< R"({"version": 1, "values": {"midi.chaseNotes": false}})";
	Song song(64, folder.path());
	if (setting == Setting::Off || setting == Setting::OffAndReset)
		run(song.client, "settings.set", {{"key", "midi.chaseNotes"}, {"value", false}});
	if (setting == Setting::OffAndReset)
		run(song.client, "settings.reset", {{"key", "midi.chaseNotes"}});
	song.add(0, {0, 20000, 60});
	song.add(1, {300, 20000, 64});
	song.add(1, {4000, 4950, 67}); // ends before the locate position
	run(song.client, "transport.locate", {{"position", 5000}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 300}});
	run(song.client, "transport.locate", {{"position", 4500}}); // while playing
	run(song.client, "audio.render", {{"frames", 600}});

	std::vector<int64_t> played = positions(5000, 300);
	for (const int64_t position : positions(4500, 600))
		played.push_back(position);
	song.check(played, chase);
}

TEST_CASE("playback that starts after a sound slot's key switch sends it again before the notes", "[integration]")
{
	// Arco, the default slot, switches with C0 (24), Pizzicato with C#0 (25), for a sample before its first note.
	Song song(64);
	const Json map = run(song.client, "articulationMap.add",
		{{"name", "Strings"}, {"articulations", {{{"name", "Pizzicato"}, {"type", "attribute"}, {"group", 0}}}},
			{"slots",
				{{{"name", "Arco"}, {"outputs", {{{"status", "note"}, {"data1", 24}, {"data2", 100}}}}},
					{{"name", "Pizzicato"}, {"articulations", {"Pizzicato"}},
						{"outputs", {{{"status", "note"}, {"data1", 25}, {"data2", 100}}}}}}}});
	run(song.client, "track.set", {{"track", song.instrument}, {"articulationMap", map.at("map").at("id")}});
	song.add(0, {1000, 1200, 62}, {"Pizzicato"});
	song.add(0, {2000, 2200, 63}, {"Pizzicato"});

	// From between the two Pizzicato notes, and from the second one: C#0 for a sample, before 63 where it starts.
	run(song.client, "transport.locate", {{"position", 1500}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 4}});
	run(song.client, "transport.locate", {{"position", 2000}});
	run(song.client, "audio.render", {{"frames", 4}});
	CHECK(song.capture(0, 8) == std::vector<float>{1, 0, 0, 0, 2, 1, 1, 1});
	CHECK(song.capture(1, 8) == std::vector<float>{25, 0, 0, 0, 88, 63, 63, 63});
}

TEST_CASE("a jump limited to parts chases the sound slot that a part continues from the part before", "[integration]")
{
	// Parts A and B play Staccato, controller 32 at 64, and part C plays Arco, which sends Staccato's off event,
	// controller 32 at 0 (#1521). B continues A's slot and sends nothing of its own: a jump into it, with the chase
	// limited to the parts under the position, takes A's controller 32 all the same, as the slot is the track's.
	Song song(64);
	const Json map = run(song.client, "articulationMap.add",
		{{"name", "Strings"}, {"articulations", {{{"name", "Staccato"}, {"type", "attribute"}, {"group", 0}}}},
			{"slots",
				{{{"name", "Arco"}},
					{{"name", "Staccato"}, {"articulations", {"Staccato"}},
						{"outputs",
							{{{"status", "controller"}, {"data1", 32}, {"data2", 64}},
								{{"status", "controller"}, {"data1", 32}, {"data2", 0}, {"off", true}}}}}}}});
	run(song.client, "track.set", {{"track", song.instrument}, {"articulationMap", map.at("map").at("id")}});
	run(song.client, "settings.set", {{"key", "midi.chaseBeyondParts"}, {"value", false}});
	// After the song's parts, 2000 samples each.
	for (const int64_t start : {48000, 50000, 52000})
	{
		const ObjectId part =
			idOf(run(song.client, "midiPart.add",
					 {{"track", song.instrument}, {"position", ticks(start)}, {"length", ticks(2000)}}),
				"part");
		run(song.client, "note.add",
			{{"part", part},
				{"notes",
					{{{"position", 0}, {"length", ticks(1000)}, {"pitch", 60}, {"velocity", 0.8},
						{"articulations", start < 52000 ? Json::array({"Staccato"}) : Json::array()}}}}});
	}
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.locate", {{"position", 47000}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 7000}});
	ControllerBytes played;
	for (const Played& message : captured(song.client))
		if (message.bytes.at(0) == 0xB0)
			played.push_back(message.bytes);
	CHECK(played == ControllerBytes{{0xB0, 32, 64}, {0xB0, 32, 0}});

	run(song.client, "transport.locate", {{"position", 50500}});
	CHECK(controllersPlayed(song.client) == ControllerBytes{{0xB0, 32, 64}});
}

TEST_CASE(
	"a MIDI track heard again with the chase limited to parts chases the sound slot a part continues", "[integration]")
{
	// As above on the MIDI track, which was disabled while playback went from part A into part B: heard again, it
	// gets A's controller 32 at 64, as B continues A's slot (#1521, #1600).
	Song song(64);
	const Json map = run(song.client, "articulationMap.add",
		{{"name", "Strings"}, {"articulations", {{{"name", "Staccato"}, {"type", "attribute"}, {"group", 0}}}},
			{"slots",
				{{{"name", "Arco"}},
					{{"name", "Staccato"}, {"articulations", {"Staccato"}},
						{"outputs", {{{"status", "controller"}, {"data1", 32}, {"data2", 64}}}}}}}});
	run(song.client, "track.set", {{"track", song.midi}, {"articulationMap", map.at("map").at("id")}});
	run(song.client, "settings.set", {{"key", "midi.chaseBeyondParts"}, {"value", false}});
	for (const int64_t start : {48000, 50000})
	{
		const ObjectId part = idOf(run(song.client, "midiPart.add",
									   {{"track", song.midi}, {"position", ticks(start)}, {"length", ticks(2000)}}),
			"part");
		run(song.client, "note.add",
			{{"part", part},
				{"notes",
					{{{"position", 0}, {"length", ticks(1000)}, {"pitch", 60}, {"velocity", 0.8},
						{"articulations", {"Staccato"}}}}}});
	}
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", false}});
	run(song.client, "transport.locate", {{"position", 47000}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 3500}});
	run(song.client, "midi.capture");
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", true}});
	CHECK(controllersPlayed(song.client, false) == ControllerBytes{{0xB0, 32, 64}});
}

TEST_CASE("the chase settings are user settings", "[integration]")
{
	Engine engine;
	Client client{engine};
	const Json list = run(client, "settings.list");
	for (const char* key : {"midi.chaseNotes", "midi.chaseControllers", "midi.chasePrograms", "midi.chasePitchBend",
			 "midi.chaseBeyondParts"})
	{
		INFO(key);
		CHECK(run(client, "settings.get", {{"key", key}}).at("value") == true);
		CHECK(list.dump().find(key) != std::string::npos);
	}
}

TEST_CASE("a MIDI sequence rendered through the test synth matches its golden file", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const ObjectId track = idOf(run(client, "track.add", {{"type", "instrument"}}), "track");
	run(client, "channel.set", {{"channel", channelOf(client, track)}, {"instrument", "testSynth"}});
	const ObjectId part =
		idOf(run(client, "midiPart.add", {{"track", track}, {"position", 0}, {"length", ticks(48000)}}), "part");
	run(client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", ticks(0)}, {"length", ticks(6000)}, {"pitch", 60}, {"velocity", 1.0}},
					{{"position", ticks(3000)}, {"length", ticks(9000)}, {"pitch", 64}, {"velocity", 0.5}},
					{{"position", ticks(9000)}, {"length", ticks(9000)}, {"pitch", 67}, {"velocity", 0.75}}}}});
	run(client, "transport.set", {{"left", 0}, {"right", 15000}, {"cycle", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 24000}});

	gnubase::test::Audio audio;
	audio.channels = 2;
	audio.sampleRate = 48000;
	const std::vector<float> left = run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 24000}})
										.at("samples")
										.get<std::vector<float>>();
	const std::vector<float> right = run(client, "audio.capture", {{"channel", 1}, {"start", 0}, {"frames", 24000}})
										 .at("samples")
										 .get<std::vector<float>>();
	for (size_t i = 0; i < left.size(); ++i)
	{
		audio.samples.push_back(left[i]);
		audio.samples.push_back(right[i]);
	}
	const gnubase::test::AudioDiff diff =
		gnubase::test::compareWithGolden("midi-sequencing", audio, 1e-5f); // sin() differs by platform
	INFO(diff.report);
	CHECK(diff.equal);
}

TEST_CASE("a MIDI track heard again when another track's solo ends is chased, after a move or after playback ran",
	"[integration]")
{
	// The part: program 9 where it starts, CC 7 at 64 at 2000; the channel: program 5, MIDI volume 50 and pan 20.
	const bool moved = GENERATE(false, true);
	CAPTURE(moved);
	Song song(64);
	const ObjectId channel = channelOf(song.client, song.midi);
	song.addControllers(1,
		{{{"position", 0}, {"type", "program"}, {"number", 9}},
			{{"position", ticks(2000)}, {"number", 7}, {"value", 0.5}}});
	run(song.client, "channel.set", {{"channel", channel}, {"program", 5}, {"midiVolume", 50}, {"midiPan", 20}});
	const ObjectId soloist = idOf(run(song.client, "track.add", {{"type", "audio"}}), "track");
	const auto solo = [&](bool on)
	{ run(song.client, "channel.set", {{"channel", channelOf(song.client, soloist)}, {"solo", on}}); };
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.locate", {{"position", 1000}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 500}});
	run(song.client, "midi.capture");
	// Soloed out while playback passes the CC 7, or jumps past it.
	solo(true);
	if (moved)
		run(song.client, "transport.locate", {{"position", 3000}});
	run(song.client, "audio.render", {{"frames", 1000}});
	CHECK(controllersPlayed(song.client, false).empty());
	solo(false);
	CHECK(controllersPlayed(song.client, false) ==
		ControllerBytes{{0xC0, 5}, {0xB0, 7, 50}, {0xB0, 10, 20}, {0xC0, 9}, {0xB0, 7, 64}});
	CHECK(controllersPlayed(song.client, false).empty());
}

TEST_CASE(
	"an instrument track enabled after playback moved or ran while it was disabled chases its parts", "[integration]")
{
	// Its part: CC 1 where it starts, program 9 at 1000.
	const bool moved = GENERATE(false, true);
	CAPTURE(moved);
	Song song(64);
	song.addControllers(0,
		{{{"position", 0}, {"number", 1}, {"value", 1.0}},
			{{"position", ticks(1000)}, {"type", "program"}, {"number", 9}}});
	run(song.client, "midi.capture", {{"start", true}});
	if (!moved)
	{
		run(song.client, "transport.play");
		run(song.client, "audio.render", {{"frames", 500}});
		run(song.client, "midi.capture");
	}
	run(song.client, "track.set", {{"track", song.instrument}, {"enabled", false}});
	if (moved)
		run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 1000}});
	run(song.client, "midi.capture");
	run(song.client, "track.set", {{"track", song.instrument}, {"enabled", true}});
	// CC 1 played before it was disabled when playback ran on: its chase sends what was in effect again.
	CHECK(controllersPlayed(song.client, false) == ControllerBytes{{0xB0, 1, 127}, {0xC0, 9}});
	CHECK(controllersPlayed(song.client, false).empty());
}

TEST_CASE("a MIDI track that leaves its instrument ends a note that another track's mute button kept from it",
	"[integration]")
{
	Song song(64);
	const auto [staying, stayingTrack] = song.addMidiTrack();
	song.add(1, {0, 20000, 64}); // both MIDI tracks' parts hold 64, but the staying track's mute drops its
	song.add(staying, {0, 20000, 64});
	run(song.client, "channel.set", {{"channel", channelOf(song.client, stayingTrack)}, {"mute", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 500}});
	run(song.client, "channel.set", {{"channel", channelOf(song.client, song.midi)}, {"output", 0}}); // rerouted
	run(song.client, "audio.render", {{"frames", 500}});
	const std::vector<float> count = song.capture(0, 1000);
	const std::vector<float> pitches = song.capture(1, 1000);
	CHECK(std::make_pair(count[499], pitches[499]) == std::make_pair(1.0f, 64.0f));
	CHECK(std::make_pair(count[500], pitches[500]) == std::make_pair(0.0f, 0.0f));
}

TEST_CASE("a MIDI track muted by its button and disabled when playback moved, enabled first and unmuted later, has its "
		  "parts chased once",
	"[integration]")
{
	const int blockSize = GENERATE(17, 64);
	CAPTURE(blockSize);
	Song song(blockSize);
	const ObjectId channel = channelOf(song.client, song.midi);
	// CC 1, which the channel doesn't send, and program 9 where the part starts; the channel's MIDI volume goes first.
	song.addControllers(
		1, {{{"position", 0}, {"number", 1}, {"value", 1.0}}, {{"position", 0}, {"type", "program"}, {"number", 9}}});
	run(song.client, "channel.set", {{"channel", channel}, {"midiVolume", 50}, {"mute", true}});
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", false}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play"); // a move while it is disabled
	run(song.client, "audio.render", {{"frames", 500}});
	run(song.client, "midi.capture");
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", true}});
	CHECK(controllersPlayed(song.client, false).empty());
	run(song.client, "channel.set", {{"channel", channel}, {"mute", false}});
	CHECK(controllersPlayed(song.client, false) == ControllerBytes{{0xB0, 7, 50}, {0xB0, 1, 127}, {0xC0, 9}});
	CHECK(controllersPlayed(song.client, false).empty());
}

TEST_CASE("a button-muted MIDI track that gets a mute lane is left out of the instrument's chase where the lane mutes",
	"[integration]")
{
	Song song(64);
	const ObjectId channel = channelOf(song.client, song.midi);
	// CC 1, which the channel doesn't send, and the channel's own program and MIDI volume.
	song.addControllers(1, {{{"position", ticks(100)}, {"number", 1}, {"value", 1.0}}});
	run(song.client, "channel.set", {{"channel", channel}, {"program", 5}, {"midiVolume", 50}, {"mute", true}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play"); // a move while only its button mutes it
	run(song.client, "audio.render", {{"frames", 64}});
	CHECK(captured(song.client).empty());
	// The mute lane takes over from the button and mutes where playback lands: the track is heard again, but its
	// channel's values wait in its strip and the instrument gets no chase.
	const ObjectId lane =
		idOf(run(song.client, "automationLane.add", {{"track", song.midi}, {"target", {{"type", "mute"}}}}), "lane");
	run(song.client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}}}});
	run(song.client, "audio.render", {{"frames", 64}});
	CHECK(captured(song.client).empty());
}

TEST_CASE("a MIDI track that its button unmutes in the block of a locate gets the locate's chase once", "[integration]")
{
	const int blockSize = GENERATE(17, 64);
	CAPTURE(blockSize);
	Song song(blockSize);
	const ObjectId channel = channelOf(song.client, song.midi);
	// The part: program 9 and CC 7 at 127 where it starts, CC 7 at 64 at 2000, which plays into the mute; the channel:
	// program 5, MIDI volume 50 and pan 20.
	song.addControllers(1,
		{{{"position", 0}, {"type", "program"}, {"number", 9}}, {{"position", 0}, {"number", 7}, {"value", 1.0}},
			{{"position", ticks(2000)}, {"number", 7}, {"value", 0.5}}});
	run(song.client, "channel.set", {{"channel", channel}, {"program", 5}, {"midiVolume", 50}, {"midiPan", 20}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 500}});
	run(song.client, "channel.set", {{"channel", channel}, {"mute", true}});
	run(song.client, "audio.render", {{"frames", 1600}});
	run(song.client, "midi.capture");
	// Unmuted and located to 1000 before the next block: the locate's chase alone, without the CC 7 the mute kept.
	run(song.client, "channel.set", {{"channel", channel}, {"mute", false}});
	run(song.client, "transport.locate", {{"position", 1000}});
	CHECK(controllersPlayed(song.client, false) ==
		ControllerBytes{{0xC0, 5}, {0xB0, 7, 50}, {0xB0, 10, 20}, {0xB0, 7, 127}, {0xC0, 9}});
	CHECK(controllersPlayed(song.client, false).empty());
}

TEST_CASE(
	"a heard track's older event of a kind its channel doesn't send keeps another track's later one", "[integration]")
{
	Song song(64);
	song.addControllers(1, {{{"position", ticks(1000)}, {"number", 2}, {"value", 0.25}}});
	const int other = song.addMidiTrack().first;
	song.addControllers(other, {{{"position", ticks(2000)}, {"number", 2}, {"value", 1.0}}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", false}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 2100}});
	CHECK(controllersPlayed(song.client, false) == ControllerBytes{{0xB0, 2, 127}});
	// Heard again, the other track's later CC 2 stays; the heard track's older one isn't chased over it.
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", true}});
	CHECK(controllersPlayed(song.client, false).empty());
}

TEST_CASE("a MIDI track heard again, also routed to another instrument in the same change, is heard there, also while "
		  "a block of the graph from before is in flight or another change follows at once",
	"[integration]")
{
	// Silent by its mute button, by another track's solo, or disabled; the change that ends it reroutes the track.
	const std::string silentBy = GENERATE("mute", "solo", "disabled");
	const bool rerouted = GENERATE(true, false);
	// Another change, whose graph is built while a block of the first one's runs, before any other block of it did.
	const bool followed = GENERATE(false, true);
	CAPTURE(silentBy, rerouted, followed);
	Song song(64);
	const ObjectId channel = channelOf(song.client, song.midi);
	// The MIDI track starts on an instrument track made after it, and moves to the song's: in the graph from before,
	// which has no edge between them, the song's instrument doesn't wait for the MIDI track.
	const ObjectId other = idOf(run(song.client, "track.add", {{"type", "instrument"}}), "track");
	run(song.client, "channel.set", {{"channel", channelOf(song.client, other)}, {"instrument", "noteProbe"}});
	run(song.client, "channel.set", {{"channel", channel}, {"output", channelOf(song.client, other)}});
	// A program, a controller and a note in the block from frame 64, the one in flight.
	song.addControllers(1,
		{{{"position", ticks(75)}, {"type", "program"}, {"number", 9}},
			{{"position", ticks(100)}, {"number", 7}, {"value", 1.0}}});
	song.add(1, {100, 125, 60});
	run(song.client, "channel.set", {{"channel", channel}, {"program", 5}, {"midiVolume", 50}, {"midiPan", 20}});
	run(song.client, "midi.capture", {{"start", true}});
	if (silentBy == "mute")
		run(song.client, "channel.set", {{"channel", channel}, {"mute", true}});
	else if (silentBy == "solo")
		run(song.client, "channel.set",
			{{"channel", channelOf(song.client, song.addMidiTrack().second)}, {"solo", true}});
	else
		run(song.client, "track.set", {{"track", song.midi}, {"enabled", false}});
	run(song.client, "transport.play");
	CHECK(controllersPlayed(song.client).empty());

	// Heard again after playback moved while it was silent: the block of the graph from before sends nothing, and the
	// instrument gets the channel's values and then the part's, chased, once.
	const ObjectId target = channelOf(song.client, rerouted ? song.instrument : other);
	const auto changed = [channel, target, rerouted](Json parameters)
	{
		parameters["channel"] = channel;
		if (rerouted)
			parameters["output"] = target;
		return parameters;
	};
	if (!followed)
		song.engine.renderAcrossNextGraph(64);
	if (silentBy == "mute")
	{
		run(song.client, "channel.set", changed({{"mute", false}}));
	}
	else if (silentBy == "solo")
	{
		run(song.client, "channel.set", changed({{"solo", true}}));
	}
	else
	{
		Json commands = {{{"command", "track.set"}, {"parameters", {{"track", song.midi}, {"enabled", true}}}}};
		if (rerouted)
			commands.push_back({{"command", "channel.set"}, {"parameters", changed({})}});
		run(song.client, "history.transaction", {{"description", "Enable"}, {"commands", commands}});
	}
	if (followed)
	{
		song.engine.renderAcrossNextGraph(64);
		run(song.client, "track.add", {{"type", "audio"}});
	}
	run(song.client, "audio.render", {{"frames", 64}});
	const Json capture = run(song.client, "midi.capture");
	ControllerBytes sent;
	for (const Json& message : capture.at("captured"))
	{
		CHECK(message.at("channel") == target); // the instrument from before gets nothing
		sent.push_back(message.at("bytes").get<std::vector<int>>());
	}
	ControllerBytes expected{{0xC0, 5}, {0xB0, 7, 50}, {0xB0, 10, 20}, {0xC0, 9}, {0xB0, 7, 127}};
	// With the other change, the block in flight already plays the graph that hears the track, and so its note.
	if (followed)
		expected.insert(expected.end(), {{0x90, 60, 102}, {0x80, 60, 0}});
	CHECK(sent == expected);
}

TEST_CASE("unmuting a MIDI track sends its values also where another track of the instrument sent later ones",
	"[integration]")
{
	Song song(64);
	// The MIDI track: CC 2 and a bank select, which play into its mute. The other track, later: CC 2 and a program.
	song.addControllers(
		1, {{{"position", 0}, {"number", 2}, {"value", 0.25}}, {{"position", 0}, {"number", 0}, {"value", 1.0}}});
	const int other = song.addMidiTrack().first;
	song.addControllers(other,
		{{{"position", ticks(1000)}, {"number", 2}, {"value", 1.0}},
			{{"position", ticks(1000)}, {"type", "program"}, {"number", 9}}});
	const ObjectId channel = channelOf(song.client, song.midi);
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "channel.set", {{"channel", channel}, {"mute", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 1100}});
	CHECK(controllersPlayed(song.client) == ControllerBytes{{0xB0, 2, 127}, {0xC0, 9}});

	// The track's own values win at its unmute, kept as it is (#1140); the bank select goes out without the other
	// track's program (automation.md).
	run(song.client, "channel.set", {{"channel", channel}, {"mute", false}});
	CHECK(controllersPlayed(song.client) == ControllerBytes{{0xB0, 0, 127}, {0xB0, 2, 32}});
}

TEST_CASE("a MIDI track heard again chases its pitch bend and sustain pedal", "[integration]")
{
	const int blockSize = GENERATE(17, 64);
	CAPTURE(blockSize);
	Song song(blockSize);
	song.addControllers(1,
		{{{"position", 0}, {"type", "pitchBend"}, {"value", 0.75}}, {{"position", 0}, {"number", 64}, {"value", 1.0}}});
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", false}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 128}});
	run(song.client, "midi.capture");
	run(song.client, "track.set", {{"track", song.midi}, {"enabled", true}});
	CHECK(controllersPlayed(song.client, false) == ControllerBytes{{0xB0, 64, 127}, {0xE0, 127, 95}});
}

TEST_CASE("a locate while playing and a cycle jump into a muted stretch release the pedals the track had down before "
		  "it without keeping them",
	"[integration]")
{
	const bool cycle = GENERATE(false, true);
	INFO((cycle ? "cycle jump" : "locate while playing"));
	Song song(64);
	song.addControllers(1,
		{{{"position", ticks(2100)}, {"number", 64}, {"value", 1.0}},
			{{"position", ticks(5000)}, {"number", 64}, {"value", 0.0}}});
	const ObjectId lane =
		idOf(run(song.client, "automationLane.add", {{"track", song.midi}, {"target", {{"type", "mute"}}}}), "lane");
	run(song.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}}, {{"position", ticks(1000)}, {"value", 1.0}},
					{{"position", ticks(2000)}, {"value", 0.0}}}}});
	if (cycle)
		run(song.client, "transport.set", {{"left", 1500}, {"right", 3000}, {"cycle", true}});
	run(song.client, "transport.locate", {{"position", 2500}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 64}});
	if (cycle)
	{
		run(song.client, "audio.render", {{"frames", 1000}});
	}
	else
	{
		run(song.client, "transport.locate", {{"position", 1500}});
		run(song.client, "audio.render", {{"frames", 564}});
	}
	CHECK(controllerValues(song.client, 64) == std::vector<int>{127, 0});
}

TEST_CASE(
	"a MIDI track that its button unmutes in the block of a cycle jump gets the jump's chase once", "[integration]")
{
	Song song(64);
	const ObjectId channel = channelOf(song.client, song.midi);
	// The part: program 9 and CC 7 at 127 where it starts, CC 7 at 64 at 2000, which plays into the mute; the channel:
	// program 5, MIDI volume 50 and pan 20.
	song.addControllers(1,
		{{{"position", 0}, {"type", "program"}, {"number", 9}}, {{"position", 0}, {"number", 7}, {"value", 1.0}},
			{{"position", ticks(2000)}, {"number", 7}, {"value", 0.5}}});
	run(song.client, "channel.set", {{"channel", channel}, {"program", 5}, {"midiVolume", 50}, {"midiPan", 20}});
	run(song.client, "transport.set", {{"left", 1000}, {"right", 1064}, {"cycle", true}});
	run(song.client, "midi.capture", {{"start", true}});
	run(song.client, "transport.locate", {{"position", 936}});
	run(song.client, "transport.play");
	run(song.client, "audio.render", {{"frames", 64}}); // 936 to 1000
	CHECK(!captured(song.client).empty());
	run(song.client, "channel.set", {{"channel", channel}, {"mute", true}});
	run(song.client, "audio.render", {{"frames", 64}}); // 1000 to 1064, muted
	CHECK(captured(song.client).empty());
	// Unmuted before the block that cycles back to 1000: the cycle jump's chase alone, once.
	run(song.client, "channel.set", {{"channel", channel}, {"mute", false}});
	run(song.client, "audio.render", {{"frames", 64}});
	ControllerBytes bytes;
	for (const Played& played : captured(song.client))
		if (played.bytes.at(0) >= 0xB0)
			bytes.push_back(played.bytes);
	CHECK(bytes == ControllerBytes{{0xC0, 5}, {0xB0, 7, 50}, {0xB0, 10, 20}, {0xB0, 7, 127}, {0xC0, 9}});
}
