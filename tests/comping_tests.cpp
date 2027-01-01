// SPDX-License-Identifier: GPL-3.0-or-later
// Lanes and comping (#99, reference manual pp. 225-228): event.toFront brings takes to the front, event.comp brings a
// lane's takes to the front in a range, and what plays follows. docs/features/comping.md describes them.
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using gnubase::engine::Client;
using gnubase::engine::Engine;
using gnubase::engine::Json;

namespace
{
	constexpr int64_t g_quarter = gnubase::time::g_ticksPerQuarter;
	constexpr int64_t g_bar = 4 * g_quarter;
	constexpr int64_t g_barSamples = 96000; // at 120 BPM

	// Frame f of the ramp file is (f + 1) / 65536: exact in float, so each take is told apart sample by sample.
	float ramp(int64_t frame)
	{
		return static_cast<float>(frame + 1) / 65536.0f;
	}

	// A sine that crosses zero every 100 frames, so that zero crossings tell events apart.
	float sine(int64_t frame)
	{
		return static_cast<float>(0.5 * std::sin(static_cast<double>(frame) * 3.14159265358979323846 / 100.0));
	}

	// Where an audio event is in its track's stack, to compare: its place (front, or its id while it has none), its
	// rank among the events at that place, and its id.
	std::array<int64_t, 3> stackPlace(const Json& event)
	{
		const auto own = event.at("front").get<int64_t>();
		const auto id = event.at("id").get<int64_t>();
		return {own != 0 ? own : id, event.value("rank", int64_t{0}), id};
	}

	struct Fixture
	{
		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			const gnubase::engine::Result result = client.call(command, parameters);
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const std::string& command, const Json& parameters)
		{
			const gnubase::engine::Result result = client.call(command, parameters);
			REQUIRE(!result.ok());
			return result.error;
		}

		Json importAudio(const Json& parameters)
		{
			const Json started = call("audioFile.import", parameters);
			const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			return job.at("result");
		}

		int64_t track(const char* type, const char* timeBase = "linear")
		{
			return call("track.add", {{"type", type}, {"timeBase", timeBase}}).at("track").at("id").get<int64_t>();
		}

		// A take of the ramp clip on a lane: from position 0, playing the clip from offset for length frames.
		int64_t take(int64_t onTrack, int64_t clip, int64_t offset, int64_t length, int lane)
		{
			const auto id = call("audioEvent.add",
				{{"track", onTrack}, {"clip", clip}, {"position", 0}, {"offset", offset}, {"length", length}})
								.at("event")
								.at("id")
								.get<int64_t>();
			call("event.set", {{"events", {id}}, {"lane", lane}});
			return id;
		}

		int64_t part(int64_t onTrack, int lane, bool mute)
		{
			const auto id = call("midiPart.add", {{"track", onTrack}, {"position", 0}, {"length", 2 * g_bar}})
								.at("part")
								.at("id")
								.get<int64_t>();
			call("event.set", {{"events", {id}}, {"lane", lane}, {"mute", mute}});
			return id;
		}

		// A clip of 9600 frames of the sine at 48 kHz, in a file in dir, with the dummy device set up to render it.
		int64_t sineClip(const std::filesystem::path& dir)
		{
			call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
			gnubase::test::Audio audio;
			audio.sampleRate = 48000;
			for (int64_t frame = 0; frame < 9600; ++frame)
				audio.samples.push_back(sine(frame));
			const std::filesystem::path file = dir / "sine.wav";
			gnubase::test::writeWav(file, audio);
			const Json media = call("media.add", {{"path", file.u8string()}}).at("media");
			return call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
		}

		Json object(const char* kind, const Json& id)
		{
			const Json project = call("project.get");
			for (const Json& item : project.at(kind))
				if (item.at("id") == id)
					return item;
			FAIL("no " << kind << " " << id);
		}

		// A clip of a 5000 frame ramp in a file in dir, with the dummy device set up to render it.
		int64_t rampClip(const std::filesystem::path& dir, int sampleRate = 48000)
		{
			call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
			gnubase::test::Audio audio;
			audio.sampleRate = sampleRate;
			for (int64_t frame = 0; frame < 5000; ++frame)
				audio.samples.push_back(ramp(frame));
			const std::filesystem::path file = dir / "ramp.wav";
			gnubase::test::writeWav(file, audio);
			const Json media = call("media.add", {{"path", file.u8string()}}).at("media");
			return call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
		}

		// The audio events or MIDI parts on a track as start and end in project samples and their lane, by start.
		std::vector<std::array<int64_t, 3>> onLanes(int64_t onTrack)
		{
			std::vector<std::array<int64_t, 3>> found;
			const Json project = call("project.get");
			for (const char* kind : {"audioEvents", "midiParts"})
				for (const Json& item : project.at(kind))
					if (item.at("track") == onTrack)
					{
						const Json info = call("event.get", {{"events", {item.at("id")}}}).at("events").at(0);
						found.push_back({info.at("start").get<int64_t>(), info.at("end").get<int64_t>(),
							item.at("lane").get<int64_t>()});
					}
			std::sort(found.begin(), found.end());
			return found;
		}

		// Plays from the project start and returns the left output channel's first frames.
		std::vector<float> render(int64_t frames)
		{
			call("transport.locate", {{"position", 0}});
			call("transport.play");
			call("audio.render", {{"frames", frames}});
			std::vector<float> output =
				call("audio.capture", {{"channel", 0}, {"start", m_rendered}, {"frames", frames}})
					.at("samples")
					.get<std::vector<float>>();
			call("transport.stop");
			call("audio.render", {{"frames", 256}});
			m_rendered += frames + 256;
			return output;
		}

		// Whether the output plays the clip frame that expected names at each position.
		static void check(const std::vector<float>& output, const std::function<int64_t(int64_t)>& expected)
		{
			size_t wrong = 0;
			size_t first = 0;
			for (size_t i = 0; i < output.size(); ++i)
				if (output[i] != ramp(expected(static_cast<int64_t>(i))) && wrong++ == 0)
					first = i;
			INFO(wrong << " wrong frames, the first at " << first);
			CHECK(wrong == 0);
		}

		Engine engine;
		Client client{engine};

	private:
		int64_t m_rendered = 0;
	};
}

TEST_CASE(
	"event.comp brings a lane's take to the front in a range, which plays and undoes as one step", "[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	gnubase::test::Audio audio;
	audio.sampleRate = 48000;
	for (int64_t frame = 0; frame < 5000; ++frame)
		audio.samples.push_back(ramp(frame));
	const std::filesystem::path file = dir.path() / "ramp.wav";
	gnubase::test::writeWav(file, audio);
	const Json media = f.call("media.add", {{"path", file.u8string()}}).at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	const int64_t track = f.track("audio");
	// Two laps of a cycle recording: the second, added last, plays.
	const int64_t first = f.take(track, clip, 0, 1000, 0);
	const int64_t second = f.take(track, clip, 2000, 1000, 1);
	const auto secondTake = [](int64_t position) { return 2000 + position; };
	Fixture::check(f.render(1000), secondTake);

	// Comping the first lap's lane from 300 to 600 splits both takes there and plays the first one in between.
	const Json comped = f.call("event.comp", {{"track", track}, {"lane", 0}, {"start", 300}, {"end", 600}});
	REQUIRE(comped.at("events").size() == 1);
	const Json piece = f.object("audioEvents", comped.at("events").at(0));
	CHECK(piece.at("position") == 300);
	CHECK(piece.at("length") == 300);
	CHECK(piece.at("lane") == 0);
	const Json project = f.call("project.get");
	CHECK(project.at("audioEvents").size() == 6);
	int onFirstLane = 0;
	for (const Json& event : project.at("audioEvents"))
		onFirstLane += event.at("lane") == 0 ? 1 : 0;
	CHECK(onFirstLane == 3);
	const auto comp = [](int64_t position) { return position >= 300 && position < 600 ? position : 2000 + position; };
	Fixture::check(f.render(1000), comp);

	// One undo step takes it all back; redo brings the comp back.
	CHECK(f.call("history.get").at("steps").back().at("action") == "Comp");
	f.call("history.undo");
	CHECK(f.call("project.get").at("audioEvents").size() == 2);
	Fixture::check(f.render(1000), secondTake);
	f.call("history.redo");
	Fixture::check(f.render(1000), comp);

	// Bringing the first take's last piece to the front plays it from 600 on, too.
	f.call("history.undo");
	f.call("event.toFront", {{"events", {first}}});
	Fixture::check(f.render(1000), [](int64_t position) { return position; });
	f.call("event.toFront", {{"events", {second}}});
	Fixture::check(f.render(1000), secondTake);

	CHECK_THAT(f.fails("event.comp", {{"track", track}, {"lane", 0}, {"start", 600}, {"end", 600}}),
		ContainsSubstring("empty"));
	CHECK_THAT(f.fails("event.comp", {{"track", track}, {"lane", 5}, {"start", 0}, {"end", 600}}),
		ContainsSubstring("nothing"));
	CHECK_THAT(f.fails("event.comp", {{"track", 12345}, {"lane", 0}, {"start", 0}, {"end", 600}}),
		ContainsSubstring("no track"));
}

TEST_CASE("a comp merges the takes that go on in each other within its range, so it glues the splits there (#3371)",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path());
	const int64_t track = f.track("audio");
	f.take(track, clip, 0, 1000, 0);
	f.take(track, clip, 2000, 1000, 1);
	const auto comp = [&](int lane, int64_t start, int64_t end)
	{ return f.call("event.comp", {{"track", track}, {"lane", lane}, {"start", start}, {"end", end}}).at("events"); };
	using Lanes = std::vector<std::array<int64_t, 3>>;
	comp(0, 300, 600);
	REQUIRE(f.onLanes(track).size() == 6);

	// A wider comp of the same lane takes the splits at 300 and 600 back on both lanes.
	CHECK(comp(0, 100, 800).size() == 1);
	CHECK(f.onLanes(track) ==
		Lanes{{0, 100, 0}, {0, 100, 1}, {100, 800, 0}, {100, 800, 1}, {800, 1000, 0}, {800, 1000, 1}});
	Fixture::check(f.render(1000), [](int64_t at) { return at >= 100 && at < 800 ? at : 2000 + at; });
	// So does one of the other lane over the whole takes, which are as they were.
	CHECK(comp(1, 0, 1000).size() == 1);
	CHECK(f.onLanes(track) == Lanes{{0, 1000, 0}, {0, 1000, 1}});
	Fixture::check(f.render(1000), [](int64_t at) { return 2000 + at; });

	// A fade between them, or another volume, keeps them apart, and undo takes a merge back with its comp.
	const auto pieces = f.call("range.split", {{"tracks", {track}}, {"start", 500}, {"end", 500}})
							.at("events")
							.get<std::vector<int64_t>>();
	REQUIRE(pieces.size() == 2);
	for (const int64_t piece : pieces)
		if (f.object("audioEvents", piece).at("lane") == 0)
			f.call("audioEvent.setFades", {{"event", piece}, {"fadeIn", {{"length", 10}}}});
		else
			f.call("audioEvent.set", {{"event", piece}, {"volume", -6.0}});
	CHECK(comp(0, 0, 1000).size() == 2);
	CHECK(f.onLanes(track).size() == 4);
	f.call("history.undo");
	f.call("history.undo");
	f.call("history.undo");
	CHECK(f.onLanes(track).size() == 4);
	CHECK(comp(1, 0, 1000).size() == 1);
	CHECK(f.onLanes(track).size() == 2);
	f.call("history.undo");
	CHECK(f.onLanes(track).size() == 4);
}

TEST_CASE("event.resize with takes sizes the takes on every lane and moves a split, up to the takes beside it (#3371)",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path());
	const int64_t track = f.track("audio");
	const int64_t first = f.take(track, clip, 0, 1000, 0);
	f.take(track, clip, 2000, 1000, 1);
	const int64_t next = f.take(track, clip, 0, 500, 0);
	f.call("event.move", {{"events", {next}}, {"delta", 2000}});
	// Lane 0 plays up to 400, lane 1 from there on.
	f.call("range.split", {{"tracks", {track}}, {"start", 400}, {"end", 400}});
	f.call("event.toFront", {{"events", {first}}});
	const auto resize = [&f](int64_t event, const char* edge, int64_t delta, const char* command = "event.resize")
	{
		return f.call(
			command, {{"events", {event}}, {"edge", edge}, {"delta", delta}, {"takes", true}, {"zeroCrossing", true}});
	};
	using Lanes = std::vector<std::array<int64_t, 3>>;
	const auto split = [](int64_t at)
	{ return Lanes{{0, at, 0}, {0, at, 1}, {at, 1000, 0}, {at, 1000, 1}, {2000, 2500, 0}}; };
	const auto plays = [](int64_t at)
	{ return [at](int64_t position) { return position < at ? position : 2000 + position; }; };
	REQUIRE(f.onLanes(track) == split(400));

	// The split moves on both lanes and what each lane plays at a time stays; the preview tells the same.
	CHECK(resize(first, "end", 100, "event.previewResize").at("audioEvents").size() == 4);
	CHECK(f.onLanes(track) == split(400));
	CHECK(resize(first, "end", 100).at("events").size() == 4);
	CHECK(f.onLanes(track) == split(500));
	Fixture::check(f.render(1000), plays(500));
	CHECK(f.call("history.get").at("steps").back().at("action") == "Resize");
	// It stays inside the takes on both of its sides.
	resize(first, "end", 5000);
	CHECK(f.onLanes(track) == split(999));
	resize(first, "end", -5000);
	CHECK(f.onLanes(track) == split(1));
	f.call("history.undo");
	f.call("history.undo");

	// An edge without a take beside it stops at the next take, from either side.
	const Json project = f.call("project.get");
	const auto last = std::find_if(project.at("audioEvents").begin(), project.at("audioEvents").end(),
		[](const Json& event) { return event.at("position") == 500; });
	REQUIRE(last != project.at("audioEvents").end());
	CHECK(resize(last->at("id").get<int64_t>(), "end", 5000).at("events").size() == 2);
	CHECK(f.onLanes(track) == Lanes{{0, 500, 0}, {0, 500, 1}, {500, 2000, 0}, {500, 2000, 1}, {2000, 2500, 0}});
	f.call("history.undo");
	CHECK(resize(next, "start", -5000).at("events").size() == 1);
	CHECK(f.onLanes(track).back() == std::array<int64_t, 3>{2000, 2500, 0}); // the clip has nothing before it
	f.call("event.resize", {{"events", {next}}, {"edge", "start"}, {"delta", 300}});
	CHECK(resize(next, "start", -5000).at("events").size() == 1);
	CHECK(f.onLanes(track).back() == std::array<int64_t, 3>{2000, 2500, 0});

	// Locked takes stay, and what doesn't move limits what does.
	for (const Json& event : project.at("audioEvents"))
		if (event.at("lane") == 1 && event.at("position") == 500)
			f.call("event.set", {{"events", {event.at("id")}}, {"lock", true}});
	resize(first, "end", 100);
	CHECK(f.onLanes(track) == split(500));
	resize(first, "end", -100);
	CHECK(f.onLanes(track) == Lanes{{0, 400, 0}, {0, 400, 1}, {400, 1000, 0}, {500, 1000, 1}, {2000, 2500, 0}});
	CHECK_THAT(f.fails("event.resize",
				   {{"events", {first}}, {"edge", "end"}, {"delta", 1}, {"takes", true}, {"mode", "moveContents"}}),
		ContainsSubstring("only sized normally"));
}

TEST_CASE("the takes at a split that event.resize moves go on in each other at another sample rate too (#3371)",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path(), 44100);
	const int64_t track = f.track("audio");
	const int64_t first = f.take(track, clip, 0, 1000, 0);
	f.take(track, clip, 2000, 1000, 1);
	f.call("range.split", {{"tracks", {track}}, {"start", 400}, {"end", 400}});
	// To 500, each side rounded on its own ends at frame 459 and starts at 460. Far right, the last frame stays.
	for (const int64_t delta : {100, 101, 102, 103, -57, -101, 5000, -5000})
	{
		CAPTURE(delta);
		const Json sized =
			f.call("event.resize", {{"events", {first}}, {"edge", "end"}, {"delta", delta}, {"takes", true}});
		CHECK(sized.at("events").size() == 4);
		std::map<int, std::vector<std::pair<int64_t, int64_t>>> frames; // of the clip, by lane
		const Json project = f.call("project.get");
		for (const Json& event : project.at("audioEvents"))
			frames[event.at("lane").get<int>()].emplace_back(event.at("offset").get<int64_t>(),
				event.at("offset").get<int64_t>() + event.at("length").get<int64_t>());
		for (auto& [lane, pieces] : frames)
		{
			CAPTURE(lane);
			std::sort(pieces.begin(), pieces.end());
			REQUIRE(pieces.size() == 2);
			CHECK(pieces[0].first == 2000 * lane);
			CHECK(pieces[0].second == pieces[1].first);
			CHECK(pieces[1].second == (2000 * lane) + 1000);
		}
		// So a comp over the split glues it. The takes end at 1088 or, by the rounding, 1089.
		CHECK(f.call("event.comp", {{"track", track}, {"lane", 0}, {"start", 0}, {"end", 1090}}).at("events").size() ==
			1);
		CHECK(f.onLanes(track).size() == 2);
		f.call("history.undo");
		f.call("history.undo");
	}
}

TEST_CASE("a comp of an audio part leaves the takes beside it in the stack, which play where it is empty (#3371)",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path());
	const int64_t track = f.track("audio");
	// Lane 1 plays up to 500, lane 2 from there on.
	f.take(track, clip, 0, 1000, 1);
	f.take(track, clip, 2000, 1000, 2);
	f.call("event.comp", {{"track", track}, {"lane", 1}, {"start", 0}, {"end", 500}});
	const auto plays = [](int64_t at) { return at < 500 ? at : 2000 + at; };
	Fixture::check(f.render(1000), plays);
	f.call("audioPart.add", {{"track", track}, {"position", 0}, {"length", 1000}, {"lane", 0}});
	f.call("event.comp", {{"track", track}, {"lane", 0}, {"start", 0}, {"end", 1000}});
	Fixture::check(f.render(1000), plays);
	CHECK(f.call("project.get").at("audioEvents").size() == 4);
}

TEST_CASE("soloLanes plays only the takes on the soloed lanes, is saved and follows its lanes (#3371)", "[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path());
	const int64_t track = f.track("audio");
	const int64_t back = f.take(track, clip, 0, 1000, 1);
	f.take(track, clip, 2000, 1000, 2);
	const auto front = [](int64_t at) { return 2000 + at; };
	const auto behind = [](int64_t at) { return at; };
	const auto solo = [&](const Json& lanes) { return f.call("track.set", {{"track", track}, {"soloLanes", lanes}}); };
	const auto soloed = [&] { return f.object("tracks", track).at("soloLanes"); };
	Fixture::check(f.render(1000), front);
	CHECK(soloed() == Json::array());

	CHECK(solo({2, 1, 1}).at("track").at("soloLanes") == Json{1, 2});
	Fixture::check(f.render(1000), front);
	solo({1});
	Fixture::check(f.render(1000), behind);
	f.call("history.undo");
	CHECK(soloed() == Json{1, 2});
	f.call("history.redo");
	Fixture::check(f.render(1000), behind);
	// A lane past the last one, which nothing is on, doesn't count; one before it does, and plays nothing.
	solo({7});
	Fixture::check(f.render(1000), front);
	solo({0});
	const std::vector<float> silent = f.render(1000);
	CHECK(std::all_of(silent.begin(), silent.end(), [](float sample) { return sample == 0.0F; }));
	solo({2});

	const std::string path = (dir.path() / "solo.dawproject").u8string();
	f.call("project.save", {{"path", path}, {"embedMedia", false}});
	f.call("project.new");
	f.call("project.load", {{"path", path}});
	CHECK(soloed() == Json{2});

	// Clean Up Lanes goes by what plays without the solo, and the solo moves with its lane.
	solo({1, 2});
	CHECK(f.call("track.cleanUpLanes", {{"tracks", {track}}}).at("removed") == Json{back});
	CHECK(soloed() == Json{0});
	Fixture::check(f.render(1000), front);
	CHECK_THAT(f.fails("track.set", {{"track", f.track("group")}, {"soloLanes", {0}}}), ContainsSubstring("lanes"));
}

TEST_CASE("a MIDI take in the background plays while its lane is soloed (#3371)", "[integration]")
{
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const auto track =
		f.call("track.add", {{"type", "instrument"}, {"instrument", "testSynth"}, {"timeBase", "linear"}})
			.at("track")
			.at("id")
			.get<int64_t>();
	// Lap 1, muted as lap 2 plays over it, has a note; lap 2 none.
	const int64_t lap = f.part(track, 0, true);
	const int64_t over = f.part(track, 1, false);
	f.call("note.add",
		{{"part", lap}, {"notes", {{{"position", 0}, {"length", g_quarter}, {"pitch", 60}, {"velocity", 0.8}}}}});
	const auto plays = [&f]
	{
		const std::vector<float> output = f.render(4800);
		return std::any_of(output.begin(), output.end(), [](float sample) { return sample != 0.0F; });
	};
	CHECK(!plays());
	f.call("track.set", {{"track", track}, {"soloLanes", {0}}});
	CHECK(plays());
	f.call("track.set", {{"track", track}, {"soloLanes", {1}}});
	f.render(4800); // the release of the note that played
	CHECK(!plays());
	// Muted with nothing over it, it is no take in the background but just muted.
	f.call("track.set", {{"track", track}, {"soloLanes", {0}}});
	f.call("event.set", {{"events", {over}}, {"mute", true}});
	CHECK(!plays());
}

TEST_CASE("event.comp in an audio part comps its events and leaves the part and other events alone", "[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path());
	const int64_t track = f.track("audio");
	const int64_t first =
		f.call("audioEvent.add",
			 {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 1000}, {"lane", 0}})
			.at("event")
			.at("id")
			.get<int64_t>();
	const int64_t second =
		f.call("audioEvent.add",
			 {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 2000}, {"length", 1000}, {"lane", 1}})
			.at("event")
			.at("id")
			.get<int64_t>();
	const int64_t part = f.call("event.toPart", {{"events", {first, second}}}).at("events").at(0).get<int64_t>();
	const int64_t outside =
		f.call(
			 "audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 2000}, {"offset", 0}, {"length", 1000}})
			.at("event")
			.at("id")
			.get<int64_t>();
	const Json partBefore = f.object("audioParts", part);

	// Comping lane 0 from 300 to 600 splits both takes of the part there; the first take's piece comes to the front.
	const Json comped =
		f.call("event.comp", {{"track", track}, {"part", part}, {"lane", 0}, {"start", 300}, {"end", 600}});
	REQUIRE(comped.at("events").size() == 1);
	const Json piece = f.object("audioEvents", comped.at("events").at(0));
	CHECK(piece.at("part") == part);
	CHECK(piece.at("position") == 300);
	CHECK(piece.at("length") == 300);
	CHECK(piece.at("lane") == 0);
	CHECK(f.object("audioParts", part) == partBefore);
	CHECK(f.call("project.get").at("audioParts").size() == 1);
	CHECK(f.object("audioEvents", outside).at("position") == 2000);
	CHECK(f.object("audioEvents", outside).at("length") == 1000);
	int inPart = 0;
	int onSecondLane = 0;
	Json otherPiece;
	const Json project = f.call("project.get");
	for (const Json& event : project.at("audioEvents"))
	{
		if (event.at("part") != part)
			continue;
		++inPart;
		if (event.at("lane") != 1)
			continue;
		++onSecondLane;
		if (event.at("position") == 300)
			otherPiece = event;
	}
	CHECK(inPart == 6);
	CHECK(onSecondLane == 3);
	REQUIRE(otherPiece.is_object());
	CHECK(stackPlace(piece) > stackPlace(otherPiece));
	CHECK(f.call("history.get").at("steps").back().at("action") == "Comp");

	// One undo step takes the splits and the comp back.
	f.call("history.undo");
	CHECK(f.call("project.get").at("audioEvents").size() == 3);
	CHECK(f.object("audioEvents", first).at("length") == 1000);
	CHECK(f.object("audioEvents", first).at("front") == 0);

	CHECK_THAT(f.fails("event.comp", {{"track", track}, {"part", 999999}, {"lane", 0}, {"start", 0}, {"end", 100}}),
		ContainsSubstring("no audio part"));
	CHECK_THAT(f.fails("event.comp", {{"track", track}, {"part", part}, {"lane", 4}, {"start", 0}, {"end", 1000}}),
		ContainsSubstring("nothing"));
	f.call("event.set", {{"events", {part}}, {"lock", true}});
	CHECK_THAT(f.fails("event.comp", {{"track", track}, {"part", part}, {"lane", 0}, {"start", 300}, {"end", 600}}),
		ContainsSubstring("locked"));
	f.call("event.set", {{"events", {part}}, {"lock", false}});
}

TEST_CASE("a split, the project file and undo keep where audio events are in the stack", "[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t track = f.track("audio");
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	const int64_t back = f.take(track, clip, 0, 1000, 0);
	const int64_t front = f.take(track, clip, 0, 1000, 1);
	CHECK(f.object("audioEvents", back).at("front") == 0); // its id orders it

	// The piece after a split comes right in front of its event: at its event's place, ranked after it (#1281). The
	// take in front keeps its place.
	const Json inFront = f.object("audioEvents", front);
	const Json pieces = f.call("event.split", {{"events", {back}}, {"positions", {500}}}).at("events");
	REQUIRE(pieces.size() == 1);
	CHECK(f.object("audioEvents", pieces.at(0)).at("front") == back);
	CHECK(f.object("audioEvents", pieces.at(0)).at("rank") == 1);
	CHECK(f.object("audioEvents", back).at("rank") == 0);
	CHECK(f.object("audioEvents", front) == inFront);

	f.call("event.toFront", {{"events", {back}}});
	const Json moved = f.object("audioEvents", back).at("front");
	CHECK(moved.get<int64_t>() > front);
	const std::string path = (dir.path() / "front.dawproject").u8string();
	f.call("project.save", {{"path", path}, {"embedMedia", false}});
	f.call("history.undo");
	CHECK(f.object("audioEvents", back).at("front") == 0);
	f.call("project.load", {{"path", path}});
	CHECK(f.object("audioEvents", back).at("front") == moved);
	CHECK(f.object("audioEvents", pieces.at(0)).at("rank") == 1);
	// New events still come in front of it.
	CHECK(f.take(track, clip, 0, 100, 2) > moved.get<int64_t>());
}

TEST_CASE("a second split leaves what plays where the pieces of a split overlap, also after undo and loading",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	gnubase::test::Audio audio;
	audio.sampleRate = 48000;
	for (int64_t frame = 0; frame < 5000; ++frame)
		audio.samples.push_back(ramp(frame));
	const std::filesystem::path file = dir.path() / "ramp.wav";
	gnubase::test::writeWav(file, audio);
	const Json media = f.call("media.add", {{"path", file.u8string()}}).at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	const int64_t track = f.track("audio");
	// An event from 0 to 2000, and a take added after it from 1300 to 1400, in front of it, playing frame 3000 on.
	const int64_t event = f.take(track, clip, 0, 2000, 0);
	const int64_t later = f.take(track, clip, 3000, 100, 1);
	f.call("event.move", {{"events", {later}}, {"delta", 1300}});
	// Split at 1000 and the right piece moved left over the left one to 500: it plays in the overlap, the take in
	// front of it from 1300 to 1400.
	const Json right = f.call("event.split", {{"events", {event}}, {"positions", {1000}}}).at("events").at(0);
	f.call("event.move", {{"events", {right}}, {"delta", -500}});
	const auto plays = [](int64_t position) -> int64_t
	{
		if (position < 500)
			return position;
		if (position >= 1300 && position < 1400)
			return 1700 + position;
		return position < 1500 ? position + 500 : -1;
	};
	Fixture::check(f.render(2000), plays);

	// Splitting the left piece before the overlap, and its piece after that inside it, changes nothing that plays.
	const Json after = f.call("event.split", {{"events", {event}}, {"positions", {250}}}).at("events").at(0);
	Fixture::check(f.render(2000), plays);
	f.call("event.split", {{"events", {after}}, {"positions", {700}}});
	Fixture::check(f.render(2000), plays);
	f.call("history.undo");
	f.call("history.undo");
	Fixture::check(f.render(2000), plays);
	f.call("history.redo");
	f.call("history.redo");
	Fixture::check(f.render(2000), plays);
	const std::string path = (dir.path() / "split.dawproject").u8string();
	f.call("project.save", {{"path", path}, {"embedMedia", false}});
	f.call("project.load", {{"path", path}});
	Fixture::check(f.render(2000), plays);
}

TEST_CASE("a split changes the stack only among the pieces of its event, also at several positions", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("audio");
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	// An early event, and three added after it, in front of it.
	const int64_t event = f.take(track, clip, 0, 4000, 0);
	std::vector<Json> others;
	for (int lane = 1; lane <= 3; ++lane)
		others.push_back(f.object("audioEvents", f.take(track, clip, 0, 1000, lane)));
	const auto othersKept = [&f, &others]
	{
		for (const Json& other : others)
			if (f.object("audioEvents", other.at("id")) != other)
				return false;
		return true;
	};

	// Split at three positions: the pieces follow each other in the stack from left to right, and the others are as
	// they were.
	const Json pieces = f.call("event.split", {{"events", {event}}, {"positions", {1000, 2000, 3000}}}).at("events");
	REQUIRE(pieces.size() == 3);
	CHECK(othersKept());
	std::vector<Json> ordered{f.object("audioEvents", event)};
	for (const Json& piece : pieces)
		ordered.push_back(f.object("audioEvents", piece));
	for (size_t i = 1; i < ordered.size(); ++i)
		CHECK(stackPlace(ordered[i]) > stackPlace(ordered[i - 1]));
	CHECK(stackPlace(ordered.back()) < stackPlace(others.front()));

	// A second split of the first piece puts its new piece between it and the second piece; the others stay.
	const Json second = f.call("event.split", {{"events", {event}}, {"positions", {500}}}).at("events").at(0);
	CHECK(othersKept());
	const auto place = [&f](const Json& id) { return stackPlace(f.object("audioEvents", id)); };
	CHECK(place(second) > place(event));
	CHECK(place(second) < place(pieces.at(0)));
	CHECK(place(pieces.at(0)) < place(pieces.at(1)));
	CHECK(place(pieces.at(2)) < stackPlace(others.front()));
}

TEST_CASE("two overlapping events at one place in the stack, as a file from before #1189 has them, play, snap, copy "
		  "and come to the front by their ids",
	"[integration]")
{
	// Event a plays the sine from frame 0 at 0, event b, added after it, from frame 50 at 1000 on: b's crossings are 50
	// samples off a's.
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.sineClip(dir.path());
	const int64_t track = f.track("audio");
	const int64_t a = f.take(track, clip, 0, 4000, 0);
	const int64_t b = f.take(track, clip, 50, 4000, 1);
	f.call("event.move", {{"events", {b}}, {"delta", 1000}});

	// The file gives b a's place, without a rank: of the two, b, with the higher id, is in front.
	const std::string path = (dir.path() / "tie.dawproject").u8string();
	f.call("project.save", {{"path", path}, {"embedMedia", false}});
	std::map<std::string, std::string> entries = gnubase::test::readZip(path);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& event : extension.at("project").at("audioEvents"))
	{
		event.erase("rank");
		if (event.at("id") == b)
			event["front"] = a;
	}
	entries["gnubase.json"] = extension.dump();
	gnubase::test::writeZip(path, entries);
	const auto load = [&f, &path, a, b]
	{
		f.call("project.new");
		f.call("project.load", {{"path", path}});
		REQUIRE(f.object("audioEvents", b).at("front") == a);
	};
	load();

	// b plays in the overlap, and zero crossings there are b's.
	const std::vector<float> output = f.render(5000);
	size_t wrong = 0;
	for (size_t i = 0; i < output.size(); ++i)
	{
		const auto position = static_cast<int64_t>(i);
		if (output[i] != sine(position < 1000 ? position : position - 950))
			++wrong;
	}
	CHECK(wrong == 0);
	CHECK(f.call("snap.zeroCrossings", {{"positions", {1030}}, {"tracks", {track}}}).at("positions").at(0) == 1050);

	// Copies and events brought to the front keep b in front of a, named in either order. Each order loads the file
	// again, so it meets the tie: the first order's toFront gives a and b places of their own.
	const auto bInFront = [&f](int64_t position)
	{
		std::optional<std::array<int64_t, 3>> aPlace;
		std::optional<std::array<int64_t, 3>> bPlace;
		const Json project = f.call("project.get");
		for (const Json& event : project.at("audioEvents"))
		{
			if (event.at("position") == position && event.at("offset") == 0)
				aPlace = stackPlace(event);
			else if (event.at("position") == position + 1000 && event.at("offset") == 50)
				bPlace = stackPlace(event);
		}
		return aPlace && bPlace && *bPlace > *aPlace;
	};
	for (const Json& named : {Json{a, b}, Json{b, a}})
	{
		INFO("named " << named.dump());
		load();
		REQUIRE(bInFront(0));
		f.call("event.copy", {{"events", named}, {"delta", 48000}});
		CHECK(bInFront(48000));
		f.call("event.toFront", {{"events", named}});
		CHECK(bInFront(0));
	}
}

TEST_CASE("pieces of a split whose ranks disagree with their ids play, snap, copy and come to the front by their ranks",
	"[integration]")
{
	// The sine in an event from 0 to 4000.
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.sineClip(dir.path());
	const int64_t track = f.track("audio");
	const int64_t event = f.take(track, clip, 0, 4000, 0);

	// Split at 2000, then the first piece again at 1000: the newest piece, from 1000 to 2000, has the higher id but
	// is behind the piece from 2000 on. That one moved left to 1050 overlaps it from 1050 to 2000 and plays there, its
	// zero crossings 50 samples off the newest piece's.
	const auto later =
		f.call("event.split", {{"events", {event}}, {"positions", {2000}}}).at("events").at(0).get<int64_t>();
	const auto newest =
		f.call("event.split", {{"events", {event}}, {"positions", {1000}}}).at("events").at(0).get<int64_t>();
	REQUIRE(newest > later);
	REQUIRE(stackPlace(f.object("audioEvents", later)) > stackPlace(f.object("audioEvents", newest)));
	f.call("event.move", {{"events", {later}}, {"delta", -950}});
	const std::vector<float> output = f.render(4000);
	size_t wrong = 0;
	for (size_t i = 0; i < output.size(); ++i)
	{
		const auto position = static_cast<int64_t>(i);
		float expected = 0.0f;
		if (position < 1050)
			expected = sine(position);
		else if (position < 3050)
			expected = sine(position + 950);
		if (output[i] != expected)
			++wrong;
	}
	CHECK(wrong == 0);
	CHECK(f.call("snap.zeroCrossings", {{"positions", {1530}}, {"tracks", {track}}}).at("positions").at(0) == 1550);

	// Copies and pieces brought to the front keep the later piece in front of the newest one, named in either order.
	// Each order undoes its toFront, which gives the pieces places of their own, so that both meet them at one place,
	// ordered by their ranks alone.
	const auto laterInFront = [&f](int64_t position)
	{
		std::optional<std::array<int64_t, 3>> newestPlace;
		std::optional<std::array<int64_t, 3>> laterPlace;
		const Json project = f.call("project.get");
		for (const Json& piece : project.at("audioEvents"))
		{
			if (piece.at("position") == position + 1000 && piece.at("offset") == 1000)
				newestPlace = stackPlace(piece);
			else if (piece.at("position") == position + 1050 && piece.at("offset") == 2000)
				laterPlace = stackPlace(piece);
		}
		return newestPlace && laterPlace && *laterPlace > *newestPlace;
	};
	int64_t delta = 0;
	for (const Json& named : {Json{newest, later}, Json{later, newest}})
	{
		INFO("named " << named.dump());
		REQUIRE(f.object("audioEvents", newest).at("front") == f.object("audioEvents", later).at("front"));
		REQUIRE(laterInFront(0));
		delta += 48000;
		f.call("event.copy", {{"events", named}, {"delta", delta}});
		CHECK(laterInFront(delta));
		f.call("event.toFront", {{"events", named}});
		CHECK(laterInFront(0));
		f.call("history.undo");
	}
}

TEST_CASE("event.toBack puts audio events and audio parts behind the others, which then play (#2906)", "[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	gnubase::test::Audio audio;
	audio.sampleRate = 48000;
	for (int64_t frame = 0; frame < 5000; ++frame)
		audio.samples.push_back(ramp(frame));
	const std::filesystem::path file = dir.path() / "ramp.wav";
	gnubase::test::writeWav(file, audio);
	const Json media = f.call("media.add", {{"path", file.u8string()}}).at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	const int64_t track = f.track("audio");
	const int64_t first = f.take(track, clip, 0, 1000, 0);
	const int64_t second = f.take(track, clip, 1000, 1000, 1);
	const int64_t third = f.take(track, clip, 2000, 1000, 2);
	const auto plays = [&f](int64_t offset)
	{ Fixture::check(f.render(1000), [offset](int64_t position) { return offset + position; }); };
	plays(2000);

	f.call("event.toBack", {{"events", {third}}});
	CHECK(f.call("history.get").at("steps").back().at("action") == "To Back");
	plays(1000);
	f.call("history.undo");
	plays(2000);
	f.call("history.redo");
	plays(1000);
	// Behind the third, which is behind the first: the first plays.
	f.call("event.toBack", {{"events", {second}}});
	plays(0);
	// An event sent back where it is already stays there, and one there can be brought to the front again.
	f.call("event.toBack", {{"events", {second}}});
	plays(0);

	// The project file keeps the order: first, third, second from the front.
	const std::string project = (dir.path() / "stack.dawproject").u8string();
	f.call("project.save", {{"path", project}, {"embedMedia", false}});
	f.call("project.load", {{"path", project}});
	plays(0);
	f.call("event.remove", {{"events", {first}}});
	plays(2000);
	f.call("history.undo");

	// Several keep their order among them, whatever order they are named in: first in front of third, both behind the
	// second.
	f.call("event.toBack", {{"events", {third, first}}});
	plays(1000);
	f.call("event.remove", {{"events", {second}}});
	plays(0);
	f.call("history.undo");
	f.call("event.toFront", {{"events", {third}}});
	plays(2000);

	// A split of an event sent back leaves both pieces behind the others.
	f.call("event.toBack", {{"events", {third}}});
	f.call("event.split", {{"events", {third}}, {"positions", {500}}});
	plays(1000);
	f.call("history.undo");

	// An audio part goes with its events, as it comes to the front with them.
	const auto part = f.call("event.toPart", {{"events", {second}}}).at("events").at(0).get<int64_t>();
	plays(1000);
	f.call("event.toBack", {{"events", {part}}});
	plays(0);
	f.call("event.toFront", {{"events", {part}}});
	plays(1000);
}

TEST_CASE("event.toBack leaves MIDI parts as they are", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("midi", "musical");
	const int64_t first = f.part(track, 0, false);
	f.part(track, 1, false);
	const Json before = f.call("project.get").at("midiParts");
	f.call("event.toBack", {{"events", {first}}});
	CHECK(f.call("project.get").at("midiParts") == before);
}

TEST_CASE("event.comp takes a piece of a clip at another sample rate that a split rounds past the range", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("audio");
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 44100}, {"channels", 1}, {"length", 44100}})
			.at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	const int64_t back = f.take(track, clip, 0, 1000, 0);
	f.take(track, clip, 0, 1000, 1);

	// In a 48 kHz project the piece from 100 to 180 is 74 clip frames long and ends a sample after 180.
	const Json comped = f.call("event.comp", {{"track", track}, {"lane", 0}, {"start", 100}, {"end", 180}});
	REQUIRE(comped.at("events").size() == 1);
	const Json piece = f.object("audioEvents", comped.at("events").at(0));
	CHECK(piece.at("lane") == 0);
	CHECK(piece.at("position") == 100);
	CHECK(piece.at("front").get<int64_t>() > back);
}

TEST_CASE("the pieces of a split play what the event played, whatever its clip's sample rate", "[integration]")
{
	// #2965: the split is at a whole sample and at a whole frame of the clip, which left a silent sample between.
	const int clipRate = GENERATE(8000, 44100, 48000, 88200);
	const int projectRate = GENERATE(44100, 48000, 96000);
	CAPTURE(clipRate, projectRate);
	const gnubase::test::TempDir dir;
	Fixture f;
	f.call("project.set", {{"sampleRate", projectRate}});
	f.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 2}});
	gnubase::test::Audio audio;
	audio.sampleRate = clipRate;
	for (int64_t frame = 0; frame < clipRate; ++frame)
		audio.samples.push_back(sine(frame));
	const std::filesystem::path file = dir.path() / "sine.wav";
	gnubase::test::writeWav(file, audio);
	const Json media = f.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const int64_t track = f.track("audio", "linear");
	const Json event = f.call("audioEvent.add",
							{{"track", track}, {"clip", clip}, {"position", 7}, {"offset", 101},
								{"length", int64_t{4000} * clipRate / projectRate}})
						   .at("event")
						   .at("id");
	constexpr int64_t frames = 4400;
	const std::vector<float> whole = f.render(frames);
	REQUIRE(*std::max_element(whole.begin(), whole.end()) > 0.4F);
	// The first frame that plays differently now, or none (-1).
	const auto differsAt = [&f, &whole]() -> int64_t
	{
		const std::vector<float> now = f.render(frames);
		const auto found = std::mismatch(whole.begin(), whole.end(), now.begin(), now.end());
		return found.first == whole.end() ? -1 : found.first - whole.begin();
	};

	SECTION("an event, split where the rounding falls either way, and glued again")
	{
		for (const int64_t at : {1028, 1029, 1030, 2047})
		{
			CAPTURE(at);
			Json pieces = f.call("event.split", {{"events", {event}}, {"positions", {at, at + 777}}}).at("events");
			REQUIRE(pieces.size() == 2);
			CHECK(differsAt() == -1);
			pieces.push_back(event);
			CHECK(f.call("event.glue", {{"events", pieces}}).at("event") == event); // one event, not a part
			CHECK(differsAt() == -1);
			f.call("history.undo");
			f.call("history.undo");
		}
	}
	SECTION("an audio part with the event")
	{
		const Json part = f.call("event.toPart", {{"events", {event}}}).at("events").at(0);
		REQUIRE(differsAt() == -1);
		for (const int64_t at : {1028, 1030})
		{
			CAPTURE(at);
			REQUIRE(f.call("event.split", {{"events", {part}}, {"positions", {at}}}).at("events").size() == 1);
			CHECK(differsAt() == -1);
			f.call("history.undo");
		}
	}
}

TEST_CASE("the pieces of a split leave no silent sample where they are transposed or stretched", "[integration]")
{
	// #2965: each such piece plays through a stretcher of its own, up to a rounding before the next one starts.
	const auto [clipRate, projectRate, inPart] = GENERATE(table<int, int, bool>({{44100, 48000, false},
		{44100, 48000, true}, {44100, 96000, false}, {8000, 48000, false}, {96000, 44100, false}}));
	const std::string how = GENERATE(as<std::string>{}, "transposed", "only the pieces before transposed",
		"only the pieces after transposed", "stretched to 0.75", "stretched to 3");
	CAPTURE(clipRate, projectRate, how, inPart);
	const gnubase::test::TempDir dir;
	Fixture f;
	f.call("project.set", {{"sampleRate", projectRate}});
	f.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 2}});
	gnubase::test::Audio audio;
	audio.sampleRate = clipRate;
	for (int64_t frame = 0; frame < clipRate; ++frame)
		audio.samples.push_back(sine(frame));
	const std::filesystem::path file = dir.path() / "sine.wav";
	gnubase::test::writeWav(file, audio);
	const Json media = f.call("media.add", {{"path", file.u8string()}}).at("media");
	const Json clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const int64_t track = f.track("audio", "linear");
	const Json event =
		f.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"length", clipRate}})
			.at("event")
			.at("id");
	const auto transpose = [&f](const Json& id) { f.call("audioEvent.set", {{"event", id}, {"transpose", 1}}); };
	double stretch = 1.0;
	if (how == "stretched to 0.75")
		stretch = 0.75;
	else if (how == "stretched to 3")
		stretch = 3.0;
	if (how == "transposed")
		transpose(event);
	else if (stretch != 1.0)
		f.call("event.resize",
			{{"events", {event}}, {"edge", "end"}, {"mode", "timeStretch"},
				{"delta", std::llround(projectRate * (stretch - 1.0))}});
	const Json whole = inPart ? f.call("event.toPart", {{"events", {event}}}).at("events").at(0) : event;

	// The first split left sample 1027 or 1001 silent with a clip of 44.1 kHz at 48 kHz; the others split its pieces.
	std::vector<int64_t> seams{stretch == 1.0 ? 1028 : 1002};
	while (seams.size() < 8)
		seams.push_back(seams.back() + 211);
	f.call("event.split", {{"events", {whole}}, {"positions", seams}});
	if (how.find("pieces") != std::string::npos)
	{
		// Transposed after the split, and every second piece only, so that a stretched one meets one that isn't.
		Json pieces = f.call("project.get").at("audioEvents");
		REQUIRE(pieces.size() == seams.size() + 1);
		std::sort(
			pieces.begin(), pieces.end(), [](const Json& a, const Json& b) { return a.at("offset") < b.at("offset"); });
		for (size_t i = how == "only the pieces before transposed" ? 0 : 1; i < pieces.size(); i += 2)
			transpose(pieces[i].at("id"));
	}
	const std::vector<float> output = f.render(3000);
	REQUIRE(*std::max_element(output.begin(), output.end()) > 0.2F);
	for (const int64_t seam : seams)
	{
		CAPTURE(seam);
		// Only silence is exactly 0 here.
		CHECK(std::count(output.begin() + seam - 12, output.begin() + seam + 12, 0.0F) == 0);
	}
}

TEST_CASE("event.comp leaves a locked take that crosses the range's edges where it is", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("audio");
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	const int64_t locked = f.take(track, clip, 0, 1000, 0);
	f.call("event.set", {{"events", {locked}}, {"lock", true}});
	f.take(track, clip, 0, 1000, 1);

	// The locked take isn't split, so it isn't within 400 to 700 and doesn't come to the front whole.
	CHECK_THAT(f.fails("event.comp", {{"track", track}, {"lane", 0}, {"start", 400}, {"end", 700}}),
		ContainsSubstring("nothing"));
	CHECK(f.object("audioEvents", locked).at("front") == 0);
	// Wholly within the range it is taken.
	const Json comped = f.call("event.comp", {{"track", track}, {"lane", 0}, {"start", 0}, {"end", 1000}});
	REQUIRE(comped.at("events").size() == 1);
	CHECK(comped.at("events").at(0) == locked);
}

TEST_CASE("MIDI takes come to the front unmuted, muting the takes on other lanes they overlap", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("midi", "musical");
	// A stacked cycle recording: the last lap plays, the others are muted.
	const int64_t first = f.part(track, 0, true);
	const int64_t second = f.part(track, 1, true);
	const int64_t third = f.part(track, 2, false);
	const int64_t other = f.track("midi", "musical");
	const int64_t elsewhere = f.part(other, 1, false);

	f.call("event.toFront", {{"events", {first}}});
	CHECK(f.object("midiParts", first).at("mute") == false);
	CHECK(f.object("midiParts", second).at("mute") == true);
	CHECK(f.object("midiParts", third).at("mute") == true);
	CHECK(f.object("midiParts", elsewhere).at("mute") == false);
	f.call("history.undo");
	CHECK(f.object("midiParts", first).at("mute") == true);
	CHECK(f.object("midiParts", third).at("mute") == false);

	// Comping the second lane in the second bar: the second take plays there, the last one around it.
	const Json comped =
		f.call("event.comp", {{"track", track}, {"lane", 1}, {"start", g_barSamples}, {"end", 2 * g_barSamples}});
	REQUIRE(comped.at("events").size() == 1);
	const Json project = f.call("project.get");
	int playing = 0;
	for (const Json& part : project.at("midiParts"))
	{
		if (part.at("track") != track)
			continue;
		const bool inRange = part.at("position") == g_bar;
		const bool plays = inRange ? part.at("lane") == 1 : part.at("lane") == 2;
		INFO("part " << part.at("id") << " on lane " << part.at("lane") << " at " << part.at("position"));
		CHECK(part.at("mute") == !plays);
		playing += plays ? 1 : 0;
	}
	CHECK(playing == 2);
	CHECK(project.at("midiParts").size() == 7);
}

TEST_CASE("an audio part's events keep their order in the stack when the part comes to the front, is copied or "
		  "pasted",
	"[unit]")
{
	Fixture f;
	const int64_t track = f.track("audio");
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	// Two takes in a part, told apart by their offsets: the first, brought to the front, plays.
	const int64_t first = f.take(track, clip, 0, 1000, 0);
	const int64_t second = f.take(track, clip, 2000, 1000, 1);
	f.call("event.toFront", {{"events", {first}}});
	const Json parts = f.call("event.toPart", {{"events", {first, second}}}).at("events");
	REQUIRE(parts.size() == 1);
	const auto part = parts.at(0).get<int64_t>();
	const auto stacked = [](const Json& event)
	{
		const auto own = event.at("front").get<int64_t>();
		return own != 0 ? own : event.at("id").get<int64_t>();
	};
	// The front place of the event at offset in the part, -1 for none.
	const auto placeIn = [&f, &stacked](const Json& inPart, int64_t offset)
	{
		const Json project = f.call("project.get");
		for (const Json& event : project.at("audioEvents"))
			if (event.at("part") == inPart && event.at("offset") == offset)
				return stacked(event);
		return int64_t{-1};
	};
	REQUIRE(placeIn(part, 0) > placeIn(part, 2000));

	// The part to the front: both come before every other event, the first still in front of the second.
	const int64_t later = f.take(track, clip, 4000, 1000, 2);
	f.call("event.toFront", {{"events", {part}}});
	CHECK(placeIn(part, 0) > placeIn(part, 2000));
	CHECK(placeIn(part, 2000) > later);

	// A copy of the part comes in front of what was added before it, as copied events do, keeping its events' order.
	const int64_t before = f.take(track, clip, 6000, 1000, 2);
	const Json copies = f.call("event.copy", {{"events", {part}}, {"delta", 0}}).at("events");
	REQUIRE(copies.size() == 1);
	CHECK(placeIn(copies.at(0), 0) > placeIn(copies.at(0), 2000));
	CHECK(placeIn(copies.at(0), 2000) > before);
	CHECK(f.object("audioEvents", before).at("front") == 0);

	// So does a pasted one.
	f.call("range.copy", {{"start", 0}, {"end", 1000}, {"tracks", {track}}});
	const Json pasted = f.call("range.paste", {{"position", 48000}}).at("events");
	const Json project = f.call("project.get");
	Json pastedPart;
	for (const Json& id : pasted)
		for (const Json& audioPart : project.at("audioParts"))
			if (audioPart.at("id") == id)
				pastedPart = id;
	REQUIRE(pastedPart.is_number());
	CHECK(placeIn(pastedPart, 0) > placeIn(pastedPart, 2000));
}

TEST_CASE("audioEvent.add, audioPart.add, midiPart.add and audioFile.import put what they add on a lane", "[unit]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t audioTrack = f.track("audio");
	const int64_t midiTrack = f.track("midi", "musical");
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();

	const Json event =
		f.call("audioEvent.add", {{"track", audioTrack}, {"clip", clip}, {"position", 0}, {"lane", 2}}).at("event");
	CHECK(event.at("lane") == 2);
	const Json audioPart =
		f.call("audioPart.add", {{"track", audioTrack}, {"position", 0}, {"length", 1000}, {"lane", 1}}).at("part");
	CHECK(audioPart.at("lane") == 1);
	const Json midiPart =
		f.call("midiPart.add", {{"track", midiTrack}, {"position", 0}, {"length", g_bar}, {"lane", 3}}).at("part");
	CHECK(midiPart.at("lane") == 3);
	CHECK(f.object("audioEvents", event.at("id")).at("lane") == 2);
	CHECK(f.object("midiParts", midiPart.at("id")).at("lane") == 3);
	// Without one, on lane 0; lanes go from 0 to 1000.
	CHECK(
		f.call("midiPart.add", {{"track", midiTrack}, {"position", 0}, {"length", g_bar}}).at("part").at("lane") == 0);
	CHECK_THAT(f.fails("midiPart.add", {{"track", midiTrack}, {"position", 0}, {"length", g_bar}, {"lane", -1}}),
		ContainsSubstring("lane"));
	CHECK_THAT(f.fails("audioPart.add", {{"track", audioTrack}, {"position", 0}, {"length", 1}, {"lane", 1001}}),
		ContainsSubstring("lane"));

	// Imported files go on the lane of the track they go on, not on the new tracks of the others.
	gnubase::test::Audio audio;
	audio.sampleRate = 48000;
	audio.samples.assign(4800, 0.25f);
	const std::filesystem::path file = dir.path() / "take.wav";
	gnubase::test::writeWav(file, audio);
	const Json imported = f.importAudio(
		{{"files", {file.u8string(), file.u8string()}}, {"track", audioTrack}, {"position", 0}, {"lane", 4}});
	REQUIRE(imported.at("events").size() == 2);
	CHECK(f.object("audioEvents", imported.at("events").at(0)).at("lane") == 4);
	CHECK(f.object("audioEvents", imported.at("events").at(0)).at("track") == audioTrack);
	CHECK(f.object("audioEvents", imported.at("events").at(1)).at("lane") == 0);
	const Json together = f.importAudio(
		{{"files", {file.u8string(), file.u8string()}}, {"track", audioTrack}, {"oneTrack", true}, {"lane", 1}});
	for (const Json& id : together.at("events"))
		CHECK(f.object("audioEvents", id).at("lane") == 1);
	// Without a track there is no lane to put them on.
	CHECK_THAT(f.fails("audioFile.import", {{"files", {file.u8string()}}, {"lane", 1}}), ContainsSubstring("track"));
}

TEST_CASE("takes copied, duplicated, pasted or brought to the front together keep their order in the stack", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("audio");
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	// Two overlapping takes on one lane, told apart by their offsets: the first, brought to the front, plays.
	const int64_t first = f.take(track, clip, 0, 1000, 1);
	const int64_t second = f.take(track, clip, 2000, 1000, 1);
	f.call("event.toFront", {{"events", {first}}});
	// Whether, of the events at position, the first take's is in front of the second's.
	const auto firstInFront = [&f](int64_t position)
	{
		int64_t firstPlace = -1;
		int64_t secondPlace = -1;
		const Json project = f.call("project.get");
		for (const Json& event : project.at("audioEvents"))
		{
			if (event.at("position") != position)
				continue;
			const auto own = event.at("front").get<int64_t>();
			const int64_t place = own != 0 ? own : event.at("id").get<int64_t>();
			(event.at("offset") == 0 ? firstPlace : secondPlace) = place;
		}
		INFO("first " << firstPlace << ", second " << secondPlace);
		return firstPlace > 0 && secondPlace > 0 && firstPlace > secondPlace;
	};
	REQUIRE(firstInFront(0));

	// The copies come back in the order named: the first take's, then the second's.
	const auto inOrderNamed = [&f](const Json& copies)
	{
		return copies.size() == 2 && f.object("audioEvents", copies.at(0)).at("offset") == 0 &&
			f.object("audioEvents", copies.at(1)).at("offset") == 2000;
	};
	CHECK(inOrderNamed(f.call("event.copy", {{"events", {first, second}}, {"delta", 48000}}).at("events")));
	CHECK(firstInFront(48000));
	CHECK(inOrderNamed(f.call("event.duplicate", {{"events", {first, second}}}).at("events")));
	CHECK(firstInFront(1000));
	// Filling from 144000 to 145000 samples, one copy of the two.
	CHECK(inOrderNamed(
		f.call("event.fillLoop", {{"events", {first, second}}, {"start", 144000}, {"end", 145000}}).at("events")));
	CHECK(firstInFront(144000));
	f.call("range.copy", {{"start", 0}, {"end", 1000}, {"tracks", {track}}});
	f.call("range.paste", {{"position", 96000}});
	CHECK(firstInFront(96000));
	// Brought to the front together, and comped, they keep it too.
	f.call("event.toFront", {{"events", {first, second}}});
	CHECK(firstInFront(0));
	f.call("event.comp", {{"track", track}, {"lane", 1}, {"start", 0}, {"end", 1000}});
	CHECK(firstInFront(0));
}

TEST_CASE("overlapping pieces of a split copied or brought to the front keep their order in any order named", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("audio");
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	// Split at 1000 and the right piece moved left over the left one to 500: the right piece plays in the overlap.
	const int64_t left = f.take(track, clip, 0, 2000, 0);
	const auto right =
		f.call("event.split", {{"events", {left}}, {"positions", {1000}}}).at("events").at(0).get<int64_t>();
	f.call("event.move", {{"events", {right}}, {"delta", -500}});
	// Whether, of the pieces at position (the left's) and 500 after it (the right's), the right one is in front.
	const auto rightInFront = [&f](int64_t position)
	{
		std::optional<std::array<int64_t, 3>> leftPlace;
		std::optional<std::array<int64_t, 3>> rightPlace;
		const Json project = f.call("project.get");
		for (const Json& event : project.at("audioEvents"))
		{
			if (event.at("position") == position && event.at("offset") == 0)
				leftPlace = stackPlace(event);
			else if (event.at("position") == position + 500 && event.at("offset") == 1000)
				rightPlace = stackPlace(event);
		}
		return leftPlace && rightPlace && *rightPlace > *leftPlace;
	};
	REQUIRE(rightInFront(0));
	int64_t delta = 0;
	for (const Json& named : {Json{left, right}, Json{right, left}})
	{
		INFO("named " << named.dump());
		delta += 48000;
		f.call("event.copy", {{"events", named}, {"delta", delta}});
		CHECK(rightInFront(delta));
		f.call("event.toFront", {{"events", named}});
		CHECK(rightInFront(0));
	}
}

TEST_CASE("audio parts copied or brought to the front together keep their order in the stack", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("audio");
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	// Two overlapping parts with a take each, told apart by their offsets; the first, brought to the front, plays.
	const auto partOf = [&f](int64_t take)
	{ return f.call("event.toPart", {{"events", {take}}}).at("events").at(0).get<int64_t>(); };
	const int64_t first = partOf(f.take(track, clip, 0, 1000, 0));
	const int64_t second = partOf(f.take(track, clip, 2000, 1000, 1));
	f.call("event.toFront", {{"events", {first}}});
	// Whether, of the takes in parts at position, the first part's is in front of the second's.
	const auto firstInFront = [&f](int64_t position)
	{
		int64_t firstPlace = -1;
		int64_t secondPlace = -1;
		const Json project = f.call("project.get");
		for (const Json& event : project.at("audioEvents"))
		{
			if (event.at("position") != position || event.at("part") == 0)
				continue;
			const auto own = event.at("front").get<int64_t>();
			const int64_t place = own != 0 ? own : event.at("id").get<int64_t>();
			(event.at("offset") == 0 ? firstPlace : secondPlace) = place;
		}
		INFO("first " << firstPlace << ", second " << secondPlace);
		return firstPlace > 0 && secondPlace > 0 && firstPlace > secondPlace;
	};
	REQUIRE(firstInFront(0));

	f.call("event.copy", {{"events", {first, second}}, {"delta", 48000}});
	CHECK(firstInFront(48000));
	f.call("event.toFront", {{"events", {first, second}}});
	CHECK(firstInFront(0));
}

TEST_CASE("a duplicated track's takes come in front, keeping their order in the stack", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("audio");
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}})
			.at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	// Two overlapping takes, the first brought to the front: on the copy the first plays too.
	const int64_t first = f.take(track, clip, 0, 1000, 0);
	f.take(track, clip, 2000, 1000, 1);
	f.call("event.toFront", {{"events", {first}}});
	const Json copy = f.call("track.duplicate", {{"track", track}}).at("track").at("id");
	int64_t firstPlace = -1;
	int64_t secondPlace = -1;
	const Json project = f.call("project.get");
	for (const Json& event : project.at("audioEvents"))
	{
		if (event.at("track") != copy)
			continue;
		CHECK(event.at("front") == 0); // in front of every event added before, as added last
		(event.at("offset") == 0 ? firstPlace : secondPlace) = event.at("id").get<int64_t>();
	}
	CHECK(secondPlace > 0);
	CHECK(firstPlace > secondPlace);
}

TEST_CASE("a muted take in front silences what lies behind it only with editing.treatMutedAudioLikeDeleted off",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	gnubase::test::Audio audio;
	audio.sampleRate = 48000;
	for (int64_t frame = 0; frame < 5000; ++frame)
		audio.samples.push_back(ramp(frame));
	const std::filesystem::path file = dir.path() / "ramp.wav";
	gnubase::test::writeWav(file, audio);
	const Json media = f.call("media.add", {{"path", file.u8string()}}).at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	const int64_t track = f.track("audio");
	// Two takes over the same place: the second, added last, is in front. Mute it.
	f.take(track, clip, 0, 1000, 0);
	const int64_t front = f.take(track, clip, 2000, 1000, 1);
	f.call("event.set", {{"events", {front}}, {"mute", true}});

	// The default treats the muted take as deleted, so the take behind it plays.
	const std::vector<float> behind = f.render(1000);
	Fixture::check(behind, [](int64_t position) { return position; });

	// With the preference off (reference manual p. 228), the muted take keeps its place and silences the one behind.
	f.call("settings.set", {{"key", "editing.treatMutedAudioLikeDeleted"}, {"value", false}});
	const std::vector<float> silenced = f.render(1000);
	CHECK(std::all_of(silenced.begin(), silenced.end(), [](float sample) { return sample == 0.0f; }));
	CHECK(silenced != behind);

	// And back on, the take behind plays again.
	f.call("settings.set", {{"key", "editing.treatMutedAudioLikeDeleted"}, {"value", true}});
	Fixture::check(f.render(1000), [](int64_t position) { return position; });
}

TEST_CASE("a muted take never crossfades: with editing.treatMutedAudioLikeDeleted off it silences the take behind it "
		  "from its start",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	f.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	gnubase::test::Audio audio;
	audio.sampleRate = 48000;
	for (int64_t frame = 0; frame < 5000; ++frame)
		audio.samples.push_back(ramp(frame));
	const std::filesystem::path file = dir.path() / "ramp.wav";
	gnubase::test::writeWav(file, audio);
	const Json media = f.call("media.add", {{"path", file.u8string()}}).at("media");
	const auto clip = f.call("clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<int64_t>();
	const int64_t track = f.track("audio");
	// The take behind from 0 to 1000, the one in front from 500 to 1500, crossfaded from the one behind, then muted.
	const int64_t behind = f.take(track, clip, 0, 1000, 0);
	const auto front = f.call("audioEvent.add",
							{{"track", track}, {"clip", clip}, {"position", 500}, {"offset", 2000}, {"length", 1000}})
						   .at("event")
						   .at("id")
						   .get<int64_t>();
	f.call("crossfade.set", {{"from", behind}, {"to", front}});
	f.call("event.set", {{"events", {front}}, {"mute", true}});

	// Treated as deleted, the muted take doesn't crossfade: the take behind plays to its end without fading out.
	Fixture::check(f.render(1000), [](int64_t position) { return position; });

	// Off, it keeps its place in the stack but plays nothing, crossfade or not: silence from where it starts.
	f.call("settings.set", {{"key", "editing.treatMutedAudioLikeDeleted"}, {"value", false}});
	const std::vector<float> output = f.render(1000);
	Fixture::check({output.begin(), output.begin() + 500}, [](int64_t position) { return position; });
	CHECK(std::all_of(output.begin() + 500, output.end(), [](float sample) { return sample == 0.0f; }));
}

TEST_CASE("track.cleanUpLanes removes what other takes hide and closes empty lanes, and the track plays the same",
	"[integration]")
{
	using Lanes = std::vector<std::array<int64_t, 3>>;
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path());
	const int64_t track = f.track("audio");

	// Three laps, of which the first is comped from 300 to 600 onto the last.
	f.take(track, clip, 0, 1000, 0);
	f.take(track, clip, 1000, 1000, 1);
	f.take(track, clip, 2000, 1000, 2);
	f.call("event.comp", {{"track", track}, {"lane", 0}, {"start", 300}, {"end", 600}});
	const std::vector<float> before = f.render(1000);
	const Lanes laps = f.onLanes(track);
	CHECK(laps.size() == 9);
	const size_t steps = f.call("history.get").at("steps").size();
	const Json cleaned = f.call("track.cleanUpLanes", {{"tracks", {track}}});
	CHECK(cleaned.at("removed").size() == 6);
	CHECK(cleaned.at("trimmed").empty());
	CHECK(f.onLanes(track) == Lanes{{0, 300, 1}, {300, 600, 0}, {600, 1000, 1}});
	CHECK(f.render(1000) == before);
	CHECK(f.call("history.get").at("steps").size() == steps + 1);
	CHECK(f.call("history.get").at("steps").back().at("action") == "Clean Up Lanes");
	f.call("history.undo");
	CHECK(f.onLanes(track) == laps);
	f.call("history.redo");
	CHECK(f.render(1000) == before);

	// With nothing left to clean up, no undo step.
	f.call("track.cleanUpLanes", {{"tracks", {track}}});
	CHECK(f.call("history.get").at("steps").size() == steps + 1);

	// A take in front that is shorter leaves both ends of the one behind it.
	const int64_t other = f.track("audio");
	const int64_t behind = f.take(other, clip, 0, 1000, 0);
	const int64_t front = f.take(other, clip, 2000, 200, 5);
	f.call("event.move", {{"events", {front}}, {"delta", 400}});
	const std::vector<float> both = f.render(1000);
	CHECK(f.call("track.cleanUpLanes", {{"tracks", {other}}}).at("trimmed") == Json({behind}));
	CHECK(f.onLanes(other) == Lanes{{0, 400, 0}, {400, 600, 1}, {600, 1000, 0}});
	CHECK(f.render(1000) == both);
	f.call("history.undo");

	// A locked take stays, and so does what no other hides.
	f.call("event.set", {{"events", {behind}}, {"lock", true}});
	CHECK(f.call("track.cleanUpLanes", {{"tracks", {other}}}).at("trimmed").empty());
	CHECK(f.onLanes(other) == Lanes{{0, 1000, 0}, {400, 600, 1}});

	CHECK_THAT(f.fails("track.cleanUpLanes", {{"tracks", {12345}}}), ContainsSubstring("no track"));
	CHECK_THAT(f.fails("track.cleanUpLanes", {{"tracks", {f.track("folder")}}}), ContainsSubstring("lanes"));
}

TEST_CASE(
	"track.cleanUpLanes leaves the audio of a track bit for bit, with fades, crossfades, muted takes and clips at "
	"another sample rate",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int sampleRate = GENERATE(48000, 44100);
	const bool autoFades = GENERATE(false, true);
	const bool mutedLikeDeleted = GENERATE(true, false);
	CAPTURE(sampleRate, autoFades, mutedLikeDeleted);
	const int64_t clip = f.rampClip(dir.path(), sampleRate);
	const int64_t track = f.track("audio");
	f.call("settings.set", {{"key", "editing.treatMutedAudioLikeDeleted"}, {"value", mutedLikeDeleted}});
	if (autoFades)
		f.call("autoFades.set",
			{{"track", track}, {"fadeIn", true}, {"fadeOut", true}, {"crossfades", true}, {"length", 2.0}});
	// Takes all over the place, from a small generator of its own, so that every run has the same.
	uint32_t seed = 7;
	const auto random = [&seed](int64_t below)
	{
		seed = (seed * 1103515245U) + 12345U;
		return static_cast<int64_t>((seed >> 16U) % static_cast<uint32_t>(below));
	};
	size_t removed = 0;
	size_t trimmed = 0;
	for (int round = 0; round < 6; ++round)
	{
		std::vector<int64_t> takes;
		for (int i = 0; i < 9; ++i)
		{
			const int64_t take = f.take(track, clip, random(3000), 100 + random(900), static_cast<int>(random(12)));
			f.call("event.move", {{"events", {take}}, {"delta", random(1200)}});
			if (random(3) == 0)
				f.call("audioEvent.setFades",
					{{"event", take}, {"fadeIn", {{"length", random(80)}}}, {"fadeOut", {{"length", random(80)}}}});
			if (random(5) == 0)
				f.call("event.set", {{"events", {take}}, {"mute", true}});
			takes.push_back(take);
		}
		const std::vector<float> before = f.render(2400);
		const Json cleaned = f.call("track.cleanUpLanes", {{"tracks", {track}}});
		removed += cleaned.at("removed").size();
		trimmed += cleaned.at("trimmed").size();
		INFO("round " << round);
		CHECK(f.render(2400) == before);
		Json left = Json::array();
		std::set<int64_t> lanes;
		const Json events = f.call("project.get").at("audioEvents");
		for (const Json& event : events)
		{
			left.push_back(event.at("id"));
			lanes.insert(event.at("lane").get<int64_t>());
		}
		CHECK(*lanes.rbegin() == static_cast<int64_t>(lanes.size()) - 1);
		f.call("event.remove", {{"events", left}});
	}
	CHECK(removed > 0);
	CHECK(trimmed > 0);
}

TEST_CASE("track.cleanUpLanes removes an audio part whose events are all hidden", "[unit]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path());
	const int64_t track = f.track("audio");
	const int64_t inside = f.take(track, clip, 0, 500, 0);
	const Json part = f.call("event.toPart", {{"events", {inside}}}).at("events").at(0);
	const int64_t front = f.take(track, clip, 1000, 400, 1);
	CHECK(f.call("track.cleanUpLanes", {{"tracks", {track}}}).at("removed").empty()); // its end shows
	f.call("audioEvent.set", {{"event", front}, {"length", 500}});
	CHECK(f.call("track.cleanUpLanes", {{"tracks", {track}}}).at("removed") == Json::array({part}));
	CHECK(f.call("project.get").at("audioParts").empty());
	CHECK(f.object("audioEvents", front).at("lane") == 0);
}

TEST_CASE("track.cleanUpLanes takes the events in an audio part as they are within its edges", "[unit]")
{
	using Lanes = std::vector<std::array<int64_t, 3>>;
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path());
	SECTION("a muted take stays where an event reaches past the edge of the part in front of it")
	{
		const int64_t track = f.track("audio");
		const int64_t behind = f.take(track, clip, 0, 1000, 0);
		const int64_t past = f.take(track, clip, 0, 300, 1);
		f.call("event.move", {{"events", {past}}, {"delta", 600}});
		f.call("event.set", {{"events", {behind, past}}, {"mute", true}});
		const int64_t inside = f.take(track, clip, 2000, 1000, 2);
		const Json part = f.call("event.toPart", {{"events", {inside}}}).at("events").at(0);
		f.call("event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", -600}});
		REQUIRE(f.object("audioEvents", inside).at("length") == 1000);

		const Json cleaned = f.call("track.cleanUpLanes", {{"tracks", {track}}});
		CHECK(cleaned.at("removed").empty());
		CHECK(cleaned.at("trimmed") == Json({behind}));
		Lanes muted;
		for (const std::array<int64_t, 3>& each : f.onLanes(track))
			if (each != std::array<int64_t, 3>{0, 1000, f.object("audioEvents", inside).at("lane").get<int64_t>()})
				muted.push_back(each);
		CHECK(muted == Lanes{{400, 1000, 0}, {600, 900, 1}});
	}
	SECTION("a part with its only event outside its edges stays, and hides nothing")
	{
		const int64_t track = f.track("audio");
		const int64_t behind = f.take(track, clip, 0, 1000, 0);
		f.call("event.set", {{"events", {behind}}, {"mute", true}});
		const int64_t inside = f.take(track, clip, 0, 1000, 1);
		const Json part = f.call("event.toPart", {{"events", {inside}}}).at("events").at(0);
		f.call("audioEvent.set", {{"event", inside}, {"position", 700}, {"length", 300}});
		f.call("event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", -500}});
		REQUIRE(f.object("audioEvents", inside).at("position") == 700);

		const Json cleaned = f.call("track.cleanUpLanes", {{"tracks", {track}}});
		CHECK(cleaned.at("removed").empty());
		CHECK(cleaned.at("trimmed").empty());
		CHECK(f.object("audioParts", part).at("length") == 500);
		CHECK(f.object("audioEvents", behind).at("length") == 1000);
	}
}

TEST_CASE("track.cleanUpLanes removes the muted MIDI takes that unmuted ones hide, and keeps those that play together",
	"[unit]")
{
	using Lanes = std::vector<std::array<int64_t, 3>>;
	Fixture f;
	const int64_t track = f.track("midi", "musical");
	f.part(track, 0, true);
	const int64_t plays = f.part(track, 2, false);
	const int64_t too = f.part(track, 4, false);
	f.call("midiPart.set", {{"part", too}, {"position", g_bar}});
	f.part(track, 5, true);
	const int64_t shown = f.part(track, 6, true);
	f.call("midiPart.set", {{"part", shown}, {"position", 2 * g_bar}});
	const Json cleaned = f.call("track.cleanUpLanes", {{"tracks", {track}}});
	CHECK(cleaned.at("removed").size() == 2);
	CHECK(cleaned.at("trimmed") == Json::array({shown}));
	// The two that play stay, on the first lanes, and the last one keeps the bar that nothing covers.
	CHECK(f.onLanes(track) ==
		Lanes{{0, 2 * g_barSamples, 0}, {g_barSamples, 3 * g_barSamples, 1}, {3 * g_barSamples, 4 * g_barSamples, 2}});
	CHECK(f.object("midiParts", plays).at("mute") == false);
	f.call("history.undo");
	CHECK(f.object("midiParts", too).at("lane") == 4);
	CHECK(f.onLanes(track).size() == 5);
}

TEST_CASE("track.fromLanes makes a track of each lane with the track's settings", "[unit]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path());
	const int64_t track = f.track("audio");
	const int64_t below = f.track("midi", "musical");
	f.call("track.set", {{"track", track}, {"name", "Voice"}, {"color", "#ff8800"}});
	const Json channel = f.object("tracks", track).at("channel");
	f.call("channel.set", {{"channel", channel}, {"volume", -6.0}});
	const int64_t first = f.take(track, clip, 0, 500, 0);
	const int64_t third = f.take(track, clip, 1000, 500, 2);
	const Json part = f.call("event.toPart", {{"events", {f.take(track, clip, 2000, 500, 2)}}}).at("events").at(0);
	f.call("event.set", {{"events", {part}}, {"lane", 2}});
	f.call("track.set", {{"track", track}, {"soloLanes", {2}}});
	const size_t steps = f.call("history.get").at("steps").size();

	const Json made = f.call("track.fromLanes", {{"tracks", {track, below}}}).at("tracks");
	REQUIRE(made.size() == 2);
	CHECK(f.call("history.get").at("steps").size() == steps + 1);
	const Json project = f.call("project.get");
	std::vector<Json> order;
	for (const Json& each : project.at("tracks"))
		order.push_back(each.at("id"));
	CHECK(order == std::vector<Json>{track, made.at(0), made.at(1), below});
	CHECK(f.object("tracks", made.at(0)).at("name") == "Voice Lane 1");
	CHECK(f.object("tracks", made.at(1)).at("name") == "Voice Lane 3");
	for (const Json& id : made)
	{
		CHECK(f.object("tracks", id).at("color") == "#ff8800");
		CHECK(f.object("tracks", id).at("soloLanes").empty()); // its lane is the only one
		CHECK(f.object("channels", f.object("tracks", id).at("channel")).at("volume") == -6.0);
	}
	// The events keep their ids and go onto the new tracks' first lane, a part's events with it.
	CHECK(f.object("audioEvents", first).at("track") == made.at(0));
	CHECK(f.object("audioEvents", third).at("track") == made.at(1));
	CHECK(f.object("audioEvents", third).at("lane") == 0);
	CHECK(f.object("audioParts", part).at("track") == made.at(1));
	for (const Json& event : project.at("audioEvents"))
		if (event.at("part") == part)
			CHECK(event.at("track") == made.at(1));
	CHECK(project.at("audioEvents").size() == 3);
	CHECK(f.onLanes(track).empty());
	CHECK(f.object("tracks", track).at("soloLanes").empty());

	f.call("history.undo");
	CHECK(f.call("project.get").at("tracks").size() == 2);
	CHECK(f.object("tracks", track).at("soloLanes") == Json{2});
	CHECK(f.object("audioEvents", third).at("lane") == 2);
	CHECK(f.object("audioEvents", third).at("track") == track);
	CHECK_THAT(f.fails("track.fromLanes", {{"tracks", {below}}}), ContainsSubstring("one lane"));
}

TEST_CASE("track.fromLanes ends the crossfades between lanes only, and refuses a frozen track", "[unit]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path());
	const int64_t track = f.track("audio");
	const auto takeAt = [&](int64_t position, int lane)
	{
		const int64_t take = f.take(track, clip, 0, 1000, lane);
		f.call("event.move", {{"events", {take}}, {"delta", position}});
		return take;
	};
	const int64_t first = takeAt(0, 0);
	const int64_t second = takeAt(800, 1);
	const int64_t third = takeAt(1600, 1);
	f.call("event.crossfade", {{"events", {first, second, third}}});
	REQUIRE(f.object("audioEvents", second).at("crossfade").at("from") == first);
	REQUIRE(f.object("audioEvents", third).at("crossfade").at("from") == second);
	f.call("track.fromLanes", {{"tracks", {track}}});
	CHECK(f.object("audioEvents", second).at("crossfade").is_null());
	CHECK(f.object("audioEvents", third).at("crossfade").at("from") == second);
	f.call("history.undo");
	CHECK(f.object("audioEvents", second).at("crossfade").at("from") == first);

	f.call("project.save", {{"path", (dir.path() / "lanes.dawproject").u8string()}}); // freeze files go next to it
	const Json job = f.call("track.freeze", {{"tracks", {track}}, {"tail", 0}}).at("job").at("id");
	REQUIRE(gnubase::test::waitForJob(f.client, job.get<uint64_t>()).at("state") == "done");
	const size_t steps = f.call("history.get").at("steps").size();
	CHECK_THAT(f.fails("track.fromLanes", {{"tracks", {track}}}), ContainsSubstring("frozen"));
	CHECK(f.call("history.get").at("steps").size() == steps);
	CHECK(f.call("project.get").at("tracks").size() == 1);
	CHECK(f.object("audioEvents", second).at("lane") == 1);
}

TEST_CASE("track.fromLanes gives pattern events their patterns on the new tracks", "[unit]")
{
	Fixture f;
	const int64_t track = f.track("midi", "musical");
	const Json pattern = f.call("pattern.add", {{"track", track}}).at("pattern").at("id");
	const auto event = [&](int lane)
	{
		const Json id =
			f.call("midiPart.add",
				 {{"track", track}, {"position", 0}, {"length", g_bar}, {"pattern", pattern}, {"lane", lane}})
				.at("part")
				.at("id");
		return id.get<int64_t>();
	};
	const int64_t first = event(0);
	const int64_t second = event(1);
	const Json made = f.call("track.fromLanes", {{"tracks", {track}}}).at("tracks");
	const std::map<int64_t, Json> onto = {{first, made.at(0)}, {second, made.at(1)}};
	for (const auto& [part, home] : onto)
	{
		const Json now = f.object("midiParts", part);
		CHECK(now.at("track") == home);
		CHECK(f.object("patterns", now.at("pattern")).at("track") == home);
	}
}

TEST_CASE(
	"track.moveLanes reorders a track's lanes with what lies on them, their solo and heights (#3371)", "[integration]")
{
	using Lanes = std::vector<std::array<int64_t, 3>>;
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path());
	const int64_t track = f.track("audio");
	const int64_t first = f.take(track, clip, 0, 300, 0);
	f.take(track, clip, 1000, 600, 1);
	const int64_t last = f.take(track, clip, 2000, 1000, 3);
	f.call("event.set", {{"events", {last}}, {"lock", true}});
	f.call("track.set", {{"track", track}, {"soloLanes", {3}}});
	f.call("trackLayout.set",
		{{"laneHeights",
			{{{"track", track}, {"lane", 3}, {"height", 80.0}}, {{"track", track}, {"lane", 0}, {"height", 30.0}}}}});
	const auto heights = [&]
	{
		std::map<int, double> byLane;
		const Json layout = f.call("trackLayout.get");
		for (const Json& each : layout.at("laneHeights"))
			byLane[each.at("lane").get<int>()] = each.at("height").get<double>();
		return byLane;
	};
	const auto move = [&](const Json& lanes, int before)
	{ f.call("track.moveLanes", {{"track", track}, {"lanes", lanes}, {"before", before}}); };
	const auto soloed = [&] { return f.object("tracks", track).at("soloLanes"); };
	const std::vector<float> before = f.render(1000);
	const Lanes old = f.onLanes(track);
	using Heights = std::map<int, double>;

	// The locked take moves with its lane too, and the track plays the same.
	move({3}, 0);
	CHECK(f.onLanes(track) == Lanes{{0, 300, 1}, {0, 600, 2}, {0, 1000, 0}});
	CHECK(soloed() == Json{0});
	CHECK(heights() == Heights{{0, 80.0}, {1, 30.0}});
	CHECK(f.render(1000) == before);
	CHECK(f.call("history.get").at("steps").back().at("action") == "Move Lanes");
	// Several go together, also past the last lane.
	move({0, 1}, 3);
	CHECK(f.onLanes(track) == Lanes{{0, 300, 2}, {0, 600, 0}, {0, 1000, 1}});
	CHECK(heights() == Heights{{1, 80.0}, {2, 30.0}});

	// The project file has the heights by the lanes' places.
	const std::string path = (dir.path() / "lanes.dawproject").u8string();
	f.call("project.save", {{"path", path}, {"embedMedia", false}});

	// A height set between the moves stays with its lane when they are undone.
	f.call("trackLayout.set", {{"laneHeights", {{{"track", track}, {"lane", 2}, {"height", 50.0}}}}});
	f.call("history.undo");
	f.call("history.undo");
	CHECK(f.onLanes(track) == old);
	CHECK(soloed() == Json{3});
	CHECK(heights() == Heights{{0, 50.0}, {3, 80.0}});
	f.call("history.redo");
	CHECK(heights() == Heights{{0, 80.0}, {1, 50.0}});

	// Clean Up Lanes takes the heights along too.
	f.call("event.remove", {{"events", {first}}});
	f.call("track.cleanUpLanes", {{"tracks", {track}}});
	CHECK(f.onLanes(track) == Lanes{{0, 1000, 0}});
	CHECK(heights().at(0) == 80.0);

	f.call("project.load", {{"path", path}});
	CHECK(heights() == Heights{{1, 80.0}, {2, 30.0}});
	CHECK(soloed() == Json{1});

	// Nowhere to go is no undo step.
	const size_t steps = f.call("history.get").at("steps").size();
	move({1}, 1);
	move({1}, 2);
	CHECK(f.call("history.get").at("steps").size() == steps);
	const auto refused = [&](int64_t of, const Json& lanes, int to)
	{ return f.fails("track.moveLanes", {{"track", of}, {"lanes", lanes}, {"before", to}}); };
	CHECK_THAT(refused(track, {3}, 0), ContainsSubstring("0 to 2"));
	CHECK_THAT(refused(track, {0}, 4), ContainsSubstring("0 to 2"));
	CHECK_THAT(refused(f.track("group"), {0}, 0), ContainsSubstring("lanes"));
	f.call("track.set", {{"track", track}, {"lock", true}});
	CHECK_THAT(refused(track, {2}, 0), ContainsSubstring("locked"));
}

TEST_CASE("event.deleteOverlaps puts takes on several lanes onto one, without those in the background (#3371)",
	"[integration]")
{
	using Lanes = std::vector<std::array<int64_t, 3>>;
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path());
	const int64_t track = f.track("audio");
	const auto all = [&]
	{
		Json ids = Json::array();
		const Json project = f.call("project.get");
		for (const Json& event : project.at("audioEvents"))
			ids.push_back(event.at("id"));
		return ids;
	};
	f.take(track, clip, 0, 1000, 1);
	f.take(track, clip, 2000, 1000, 2);
	f.call("event.comp", {{"track", track}, {"lane", 1}, {"start", 300}, {"end", 600}});
	const std::vector<float> before = f.render(1000);
	const Json taken = all();
	REQUIRE(taken.size() == 6);

	const Json result = f.call("event.deleteOverlaps", {{"events", taken}});
	CHECK(result.at("removed").size() == 3);
	CHECK(f.onLanes(track) == Lanes{{0, 300, 1}, {300, 600, 1}, {600, 1000, 1}});
	CHECK(f.render(1000) == before);
	f.call("history.undo");
	CHECK(all() == taken);

	// In an audio part its events go onto one of the part's lanes, and only the selected ones count.
	const int64_t other = f.track("audio");
	const int64_t behind = f.take(other, clip, 0, 1000, 0);
	const int64_t front = f.take(other, clip, 2000, 200, 1);
	const int64_t third = f.take(other, clip, 3000, 1000, 2);
	f.call("event.toBack", {{"events", {third}}});
	f.call("event.move", {{"events", {front}}, {"delta", 400}});
	f.call("event.toPart", {{"events", {behind, front, third}}});
	const std::vector<float> both = f.render(1000);
	const Json cut = f.call("event.deleteOverlaps", {{"events", {behind, front}}});
	CHECK(cut.at("removed") == Json::array());
	CHECK(cut.at("events").size() == 3);
	CHECK(f.onLanes(other) == Lanes{{0, 400, 0}, {0, 1000, 2}, {400, 600, 0}, {600, 1000, 0}});
	CHECK(f.render(1000) == both);
	f.call("history.undo");
	f.call("event.set", {{"events", {front}}, {"lock", true}});
	CHECK_THAT(f.fails("event.deleteOverlaps", {{"events", {behind, front}}}), ContainsSubstring("locked"));
}

TEST_CASE("event.setToRegion makes an event play another take of its clip (#3371)", "[integration]")
{
	const gnubase::test::TempDir dir;
	Fixture f;
	const int64_t clip = f.rampClip(dir.path());
	const int64_t track = f.track("audio");
	const int64_t event = f.take(track, clip, 0, 1000, 1);
	const auto region = [&](int64_t of, int64_t start, int64_t end)
	{
		return f.call("clip.addRegion", {{"clip", of}, {"start", start}, {"end", end}})
			.at("region")
			.at("id")
			.get<int64_t>();
	};
	region(clip, 0, 1000);
	const int64_t second = region(clip, 1000, 1800);
	f.call("event.setToRegion", {{"event", event}, {"region", second}});
	const Json set = f.object("audioEvents", event);
	CHECK(set.at("offset") == 1000);
	CHECK(set.at("length") == 800);
	CHECK(set.at("position") == 0);
	CHECK(set.at("lane") == 1);
	Fixture::check(f.render(800), [](int64_t at) { return 1000 + at; });
	// Again changes nothing.
	const size_t steps = f.call("history.get").at("steps").size();
	CHECK(f.call("history.get").at("steps").back().at("action") == "Set to Region");
	f.call("event.setToRegion", {{"event", event}, {"region", second}});
	CHECK(f.call("history.get").at("steps").size() == steps);
	f.call("history.undo");
	CHECK(f.object("audioEvents", event).at("length") == 1000);

	CHECK_THAT(f.fails("event.setToRegion", {{"event", event}, {"region", region(f.rampClip(dir.path()), 0, 9)}}),
		ContainsSubstring("no region"));
	CHECK_THAT(f.fails("event.setToRegion", {{"event", 9999}, {"region", second}}), ContainsSubstring("no audio"));
	f.call("event.set", {{"events", {event}}, {"lock", true}});
	CHECK_THAT(f.fails("event.setToRegion", {{"event", event}, {"region", second}}), ContainsSubstring("locked"));
}
