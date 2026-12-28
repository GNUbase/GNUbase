// SPDX-License-Identifier: GPL-3.0-or-later
// Track delay (#2930, docs/features/playback.md): channel.set's delay plays a track's events later or earlier.
#include "engine/audiofile/audiofile.h"
#include "engine/document/document.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/midifile/smf.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::ticks;

namespace
{
	constexpr int64_t g_ms = 48; // samples at 48 kHz

	Json run(Client& client, const std::string& command, Json parameters = Json::object(),
		std::chrono::milliseconds timeout = g_callTimeout)
	{
		const Result result = client.call(command, std::move(parameters), timeout);
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		if (result.value.contains("job") && result.value.at("job").is_object())
		{
			const Json job = gnubase::test::waitForJob(client, result.value.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			return job.at("result");
		}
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

	// A project whose events all start later by moved samples, to compare one with a delay against.
	class Song
	{
	public:
		explicit Song(int blockSize = 64, int64_t moved = 0) : m_moved(moved)
		{
			run(client, "audio.setDevice", {{"blockSize", blockSize}, {"inputChannels", 0}, {"captureSeconds", 8}});
			run(client, "project.save", {{"path", (dir.path() / "song.dawproject").u8string()}});
		}

		Added add(const char* type, Json more = Json::object())
		{
			more["type"] = type;
			more["timeBase"] = "linear";
			const Json added = run(client, "track.add", more);
			return {added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>()};
		}

		// Plays a ramp, every sample different, from position on: length frames from the clip's frame offset.
		void addAudio(const Added& track, int64_t position, int64_t offset, int64_t length)
		{
			if (m_clip == 0)
			{
				gnubase::test::Audio audio;
				audio.channels = 2;
				for (int frame = 0; frame < 60000; ++frame)
					for (int channel = 0; channel < 2; ++channel)
						audio.samples.push_back(static_cast<float>(frame + 1) / (channel == 0 ? 65536.0F : -131072.0F));
				const auto file = dir.path() / "ramp.wav";
				gnubase::test::writeWav(file, audio);
				const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
				m_clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
			}
			run(client, "audioEvent.add",
				{{"track", track.track}, {"clip", m_clip}, {"position", position + m_moved}, {"offset", offset},
					{"length", length}});
		}

		// An empty part for a second from position on.
		ObjectId addPart(const Added& track, int64_t position)
		{
			return run(
				client, "midiPart.add", {{"track", track.track}, {"position", position + m_moved}, {"length", 48000}})
				.at("part")
				.at("id")
				.get<ObjectId>();
		}

		// A note from start to end, in samples from the part's start at 120 BPM.
		void addNote(ObjectId part, int64_t start, int64_t end, int pitch)
		{
			run(client, "note.add",
				{{"part", part},
					{"notes",
						{{{"position", ticks(start)}, {"length", ticks(end - start)}, {"pitch", pitch},
							{"velocity", 0.8}}}}});
		}

		void delay(const Added& track, double ms)
		{
			run(client, "channel.set", {{"channel", track.channel}, {"delay", ms}});
		}

		Json channel(const Added& track)
		{
			const Json project = run(client, "project.get");
			for (const Json& channel : project.at("channels"))
				if (channel.at("id") == track.channel)
					return channel;
			return {};
		}

		const RenderChannel& rendered(const Added& track)
		{
			const RenderSnapshot& snapshot = engine.renderSnapshots().acquire();
			const auto found = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
				[&](const RenderChannel& channel) { return channel.id == track.channel; });
			REQUIRE(found != snapshot.channels.end());
			return *found;
		}

		// Both output channels for that many frames from now, one after the other.
		std::vector<float> render(int64_t frames)
		{
			run(client, "audio.render", {{"frames", frames}}, std::chrono::seconds(60));
			std::vector<float> samples;
			for (const int channel : {0, 1})
			{
				const auto captured =
					run(client, "audio.capture", {{"channel", channel}, {"start", m_rendered}, {"frames", frames}})
						.at("samples")
						.get<std::vector<float>>();
				REQUIRE(captured.size() == static_cast<size_t>(frames));
				samples.insert(samples.end(), captured.begin(), captured.end());
			}
			m_rendered += frames;
			return samples;
		}

		// Playback from position on, for that many frames.
		std::vector<float> play(int64_t position, int64_t frames)
		{
			run(client, "transport.locate", {{"position", position}});
			run(client, "transport.play");
			std::vector<float> samples = render(frames);
			run(client, "transport.stop");
			return samples;
		}

		std::vector<float> exported(const char* command, Json parameters)
		{
			if (std::string(command) == "mixdown.export")
			{
				parameters["folder"] = dir.path().u8string();
				parameters["name"] = "mix";
				parameters["conflicts"] = "overwrite";
				parameters["sampleFormat"] = "float32";
			}
			else
			{
				parameters["path"] = (dir.path() / "quick.wav").u8string();
			}
			const Json result = run(client, command, std::move(parameters));
			const std::string path = result.contains("files") ? result.at("files").at(0).at("path").get<std::string>()
															  : (dir.path() / "quick.wav").u8string();
			const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
			const AudioFileInfo info = reader->info();
			std::vector<float> samples(static_cast<size_t>(info.frames * info.channels));
			REQUIRE(reader->read(samples.data(), static_cast<size_t>(info.frames)) == static_cast<size_t>(info.frames));
			return samples;
		}

		gnubase::test::TempDir dir;
		Engine engine;
		Client client{engine};

	private:
		int64_t m_moved = 0;
		int64_t m_rendered = 0;
		ObjectId m_clip = 0;
	};

	float peak(const std::vector<float>& samples)
	{
		float result = 0.0F;
		for (const float sample : samples)
			result = std::max(result, std::abs(sample));
		return result;
	}

	// Where two renders first differ, or -1.
	int64_t firstDifference(const std::vector<float>& a, const std::vector<float>& b)
	{
		REQUIRE(a.size() == b.size());
		const auto at = std::mismatch(a.begin(), a.end(), b.begin());
		return at.first == a.end() ? -1 : at.first - a.begin();
	}
}

TEST_CASE("a delay plays audio events later or earlier, as if they were moved, for any block size", "[integration]")
{
	const int blockSize = GENERATE(64, 100, 333);
	const double ms = GENERATE(5.0, -5.0, 0.25, -0.25);
	INFO("block size " << blockSize << ", delay " << ms);
	const auto fill = [](Song& song)
	{
		const Added track = song.add("audio");
		song.addAudio(track, 1000, 50, 2000);
		song.addAudio(track, 2500, 9000, 700); // in front of the first one's end
		return track;
	};
	Song delayed(blockSize);
	const Added track = fill(delayed);
	delayed.delay(track, ms);
	Song moved(blockSize, std::llround(ms * g_ms));
	fill(moved);

	const std::vector<float> samples = delayed.play(0, 5000);
	const auto start = static_cast<size_t>(1000 + std::llround(ms * g_ms));
	CHECK(samples[start - 1] == 0.0F);
	CHECK(samples[start] == 51.0F / 65536.0F);
	CHECK(firstDifference(samples, moved.play(0, 5000)) == -1);
	// Playback that starts in an event, or between where it is and where it plays.
	for (const int64_t position : {900, 1010, 2600})
		CHECK(firstDifference(delayed.play(position, 1000), moved.play(position, 1000)) == -1);
}

TEST_CASE("audio that a delay moves before the project start plays on from the start", "[integration]")
{
	Song song;
	const Added track = song.add("audio");
	song.addAudio(track, 0, 0, 1000);
	song.delay(track, -10.0);
	const std::vector<float> samples = song.play(0, 1000);
	for (size_t frame = 0; frame < 1000; ++frame)
	{
		INFO("frame " << frame);
		REQUIRE(samples[frame] == (frame < 520 ? static_cast<float>(frame + 481) / 65536.0F : 0.0F));
	}
	CHECK(song.exported("mixdown.quickExport", Json::object()).size() == 2 * 520); // from the project's start
}

TEST_CASE("a cycle plays delayed events as if they were moved, for any block size", "[integration]")
{
	const int blockSize = GENERATE(64, 333);
	const double ms = GENERATE(5.0, -5.0);
	INFO("block size " << blockSize << ", delay " << ms);
	const auto fill = [](Song& song)
	{
		const Added audio = song.add("audio");
		song.addAudio(audio, 2300, 0, 400);     // across the left locator
		song.addAudio(audio, 4700, 3000, 1000); // across the right one
		const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
		const ObjectId part = song.addPart(probe, 1000);
		song.addNote(part, 1300, 2000, 60); // before the left locator, 2400; 100 samples after it
		song.addNote(part, 1400, 1800, 64); // on it
		song.addNote(part, 3850, 3975, 67); // to just before the right one, 5000
		song.addNote(part, 4000, 4500, 71); // on it
		run(song.client, "transport.set", {{"left", 2400}, {"right", 5000}, {"cycle", true}});
		return std::vector<Added>{audio, probe};
	};
	Song delayed(blockSize);
	for (const Added& track : fill(delayed))
		delayed.delay(track, ms);
	Song moved(blockSize, std::llround(ms * g_ms));
	fill(moved);
	const std::vector<float> samples = delayed.play(1000, 12000);
	CHECK(peak(samples) > 1.0F);
	CHECK(firstDifference(samples, moved.play(1000, 12000)) == -1);
}

TEST_CASE("a delay plays the notes, controllers and expressions of MIDI and instrument tracks later or earlier",
	"[integration]")
{
	const double ms = GENERATE(20.0, -20.0);
	INFO("delay " << ms);
	const auto samples = static_cast<int64_t>(ms) * g_ms;
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	const Added midi = song.add("midi", {{"output", probe.channel}});
	for (const Added& track : {probe, midi})
	{
		const ObjectId part = song.addPart(track, 4800);
		song.addNote(part, 0, 4800, track.track == midi.track ? 48 : 60);
		run(song.client, "controller.add",
			{{"part", part}, {"controllers", {{{"position", ticks(2400)}, {"number", 1}, {"value", 1.0}}}}});
	}
	song.delay(midi, ms);

	// Only the MIDI track's: the instrument plays its own notes where they are.
	const RenderChannel delayed = song.rendered(midi);
	const RenderChannel own = song.rendered(probe);
	REQUIRE(delayed.notes.size() == 1);
	CHECK(delayed.notes[0].start == 4800 + samples);
	CHECK(delayed.notes[0].end == 9600 + samples);
	REQUIRE(delayed.controllers.size() == 1);
	CHECK(delayed.controllers[0].position == 7200 + samples);
	REQUIRE(own.notes.size() == 1);
	CHECK(own.notes[0].start == 4800);
	const std::vector<float> played = song.play(0, 12000);
	for (const int64_t frame : {4800 + samples, 9600 + samples})
	{
		INFO("frame " << frame);
		const auto at = static_cast<size_t>(frame);
		CHECK(std::abs(played[at] - played[at - 1]) == 1.0F); // the count of sounding notes
	}
	CHECK(played[4799] == (ms < 0 ? 1.0F : 0.0F));
}

TEST_CASE("MIDI that a delay moves before the project start plays at it, notes with their length", "[integration]")
{
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	const ObjectId part = song.addPart(probe, 0);
	song.addNote(part, 0, 1200, 60);
	song.addNote(part, 500, 1000, 64); // shorter than the delay
	song.addNote(part, 4800, 7200, 67);
	Json controllers = Json::array();
	for (int64_t i = 0; i < 96; ++i)
		controllers.push_back({{"position", ticks(i * 25)}, {"number", 1}, {"value", static_cast<double>(i) / 100.0}});
	controllers.push_back({{"position", ticks(50)}, {"number", 7}, {"value", 0.5}});
	run(song.client, "controller.add", {{"part", part}, {"controllers", controllers}});
	song.delay(probe, -50.0); // 2400 samples

	const RenderChannel channel = song.rendered(probe);
	REQUIRE(channel.notes.size() == 3);
	CHECK(channel.notes[0].start == 0);
	CHECK(channel.notes[0].end == 1200);
	CHECK(channel.notes[1].start == 0);
	CHECK(channel.notes[1].end == 500);
	CHECK(channel.notes[2].start == 2400);
	// The last of each controller: 96 at one sample would crowd the block's events.
	REQUIRE(channel.controllers.size() == 2);
	CHECK(channel.controllers[0].number == 7);
	CHECK(channel.controllers[1].number == 1);
	CHECK(channel.controllers[1].value > 0xF0000000U);
	const std::vector<float> played = song.play(0, 6000);
	for (const auto& [frame, count] : std::map<size_t, float>{
			 {0, 2.0F}, {499, 2.0F}, {500, 1.0F}, {1199, 1.0F}, {1200, 0.0F}, {2399, 0.0F}, {2400, 1.0F}, {4800, 0.0F}})
	{
		INFO("frame " << frame);
		CHECK(played[frame] == count);
	}
}

TEST_CASE("a part goes on for the release phases of the notes that a delay holds at the project start", "[integration]")
{
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	const ObjectId part = song.addPart(probe, 0);
	run(song.client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", 0}, {"length", ticks(1200)}, {"pitch", 60}, {"velocity", 0.8},
					{"releaseLength", ticks(4000)},
					{"expressions", {{{"type", "brightness"}, {"position", ticks(5000)}, {"value", 1.0}}}}}}}});
	song.delay(probe, -1000.0); // the whole part
	const RenderChannel channel = song.rendered(probe);
	REQUIRE(channel.expressions.size() >= 1);
	CHECK(channel.expressions.back().position == 5000);
	REQUIRE(channel.midiParts.size() == 1);
	CHECK(channel.midiParts[0].end == 5200); // so render in place renders the point
}

TEST_CASE("a delay is the same time at any tempo", "[integration]")
{
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	const ObjectId part = song.addPart(probe, 0);
	song.addNote(part, 0, 12000, 60);
	song.addNote(part, 24000, 36000, 64);
	run(song.client, "track.set", {{"track", probe.track}, {"timeBase", "musical"}});
	run(song.client, "project.set", {{"tempoTrackActive", true}});
	run(song.client, "tempo.add", {{"position", ticks(24000)}, {"bpm", 60.0}, {"ramp", false}});
	const std::vector<RenderNote> before = song.rendered(probe).notes;
	song.delay(probe, 100.0);
	const std::vector<RenderNote> after = song.rendered(probe).notes;
	REQUIRE(before.size() == 2);
	REQUIRE(after.size() == 2);
	CHECK(before[1].end == 48000); // half as fast
	for (size_t i = 0; i < 2; ++i)
	{
		CHECK(after[i].start == before[i].start + (100 * g_ms));
		CHECK(after[i].end == before[i].end + (100 * g_ms));
	}
}

TEST_CASE("automation, auditioning and the events' positions stay where they are with a delay", "[integration]")
{
	Song song;
	const Added track = song.add("audio");
	song.addAudio(track, 1000, 0, 4000);
	const Json lane = run(song.client, "automationLane.add", {{"track", track.track}, {"target", {{"type", "volume"}}}})
						  .at("lane")
						  .at("id");
	run(song.client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 2000}, {"value", 0.5}}}}});
	const Json events = run(song.client, "project.get").at("audioEvents");
	const auto automation = [&]
	{
		const RenderChannel& channel = song.rendered(track);
		REQUIRE(channel.automation.size() == 1);
		REQUIRE(channel.automation[0].points.size() == 1);
		return channel.automation[0].points[0].position;
	};
	const int64_t automated = automation();
	const auto audition = [&]
	{
		run(song.client, "audition.start", {{"track", track.track}, {"position", 1000}, {"end", 1500}});
		std::vector<float> samples = song.render(1000);
		run(song.client, "audition.stop");
		song.render(4800); // its fade out
		return samples;
	};
	const std::vector<float> written = audition();
	CHECK(peak(written) > 0.0F);
	song.delay(track, 10.0);
	CHECK(song.rendered(track).audioEvents.at(0).start == 1480);
	CHECK(firstDifference(audition(), written) == -1);
	CHECK(run(song.client, "project.get").at("audioEvents") == events);
	CHECK(automation() == automated);
}

TEST_CASE("cleaning up the lanes of a track with a delay trims its events where they are", "[integration]")
{
	Song song;
	const Added track = song.add("audio");
	song.addAudio(track, 1000, 0, 1000);
	song.addAudio(track, 1500, 5000, 1000); // in front of the first one's end
	song.delay(track, 5.0);
	const std::vector<float> before = song.play(0, 4000);
	run(song.client, "track.cleanUpLanes", {{"tracks", {track.track}}});
	const Json project = run(song.client, "project.get");
	const Json& events = project.at("audioEvents");
	REQUIRE(events.size() == 2);
	CHECK(events.at(0).at("position") == 1000);
	CHECK(events.at(0).at("length") == 500);
	CHECK(firstDifference(song.play(0, 4000), before) == -1);
}

TEST_CASE("projects with delays render bit-identical for any number of threads, in real time and as a mixdown",
	"[integration]")
{
	const auto render = [](int threads)
	{
		Song song(128);
		double ms = -30.0;
		for (int64_t i = 0; i < 4; ++i)
		{
			const Added audio = song.add("audio");
			song.addAudio(audio, 1000 + (500 * i), i * 4000, 9000);
			const Added synth = song.add("instrument", {{"instrument", "testSynth"}});
			song.addNote(song.addPart(synth, 2000), i * 300, 8000, 60 + static_cast<int>(i));
			for (const Added& track : {audio, synth})
			{
				run(song.client, "channel.set", {{"channel", track.channel}, {"volume", -18.0}});
				song.delay(track, ms += 7.3);
			}
		}
		run(song.client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
		return std::pair{song.play(0, 20000), song.exported("mixdown.export", {{"start", 0}, {"end", 20000}})};
	};
	const auto one = render(1);
	CHECK(peak(one.first) > 0.05F);
	// The mixdown has what playback has, sample by sample.
	std::vector<float> interleaved;
	for (size_t frame = 0; frame < 20000; ++frame)
		for (const size_t channel : {0, 1})
			interleaved.push_back(one.first[(channel * 20000) + frame]);
	CHECK(firstDifference(one.second, interleaved) == -1);
	for (const int threads : {2, 8})
	{
		const auto more = render(threads);
		CHECK(more.first == one.first);
		CHECK(more.second == one.second);
	}
}

TEST_CASE("a frozen track has its delay in the freeze file and can't change it", "[integration]")
{
	const double ms = GENERATE(12.5, -12.5);
	INFO("delay " << ms);
	Song song;
	const Added audio = song.add("audio");
	song.addAudio(audio, 1000, 0, 5000);
	const Added synth = song.add("instrument", {{"instrument", "testSynth"}});
	song.addNote(song.addPart(synth, 0), 0, 6000, 60);
	song.delay(audio, ms);
	song.delay(synth, ms);
	const auto mix = [&] { return song.exported("mixdown.export", {{"start", 0}, {"end", 12000}}); };
	const std::vector<float> live = mix();
	run(song.client, "track.freeze", {{"tracks", {audio.track, synth.track}}, {"tail", 1}});
	CHECK(song.rendered(audio).delay == 0);
	const std::vector<float> frozen = mix();
	REQUIRE(frozen.size() == live.size());
	float difference = 0.0F;
	for (size_t i = 0; i < live.size(); ++i)
		difference = std::max(difference, std::abs(live[i] - frozen[i]));
	CHECK(difference < 1e-6F);
	CHECK_THAT(reject(song.client, "channel.set", {{"channel", audio.channel}, {"delay", 1.0}}),
		ContainsSubstring("unfreeze"));
	song.delay(audio, ms); // what it is
	run(song.client, "track.unfreeze", {{"tracks", {audio.track, synth.track}}});
	song.delay(audio, 1.0);
}

TEST_CASE(
	"a delayed track's notes restart modulators where they play, also frozen or silenced by solo", "[integration]")
{
	const double ms = GENERATE(12.5, -12.5);
	INFO("delay " << ms);
	Song song;
	const Added synth = song.add("instrument", {{"instrument", "testSynth"}});
	song.addNote(song.addPart(synth, 0), 24000, 30000, 60);
	song.delay(synth, ms);
	const Added midi = song.add("midi");
	song.addNote(song.addPart(midi, 0), 24000, 30000, 60);
	song.delay(midi, ms);
	const Added other = song.add("audio");
	for (const Added& trigger : {synth, midi})
	{
		const Json modulator = run(song.client, "modulator.add",
			{{"track", other.track}, {"type", "lfo"}, {"parameters", {{"retriggerMode", 2}}}})
								   .at("modulator")
								   .at("id");
		run(song.client, "modulator.set", {{"modulator", modulator}, {"trigger", trigger.track}});
	}
	const auto triggers = [&song, &other]
	{
		std::vector<std::vector<int64_t>> result;
		for (const RenderModulator& modulator : song.rendered(other).modulators)
			result.push_back(modulator.triggers);
		return result;
	};
	const std::vector<int64_t> played = {24000 + static_cast<int64_t>(ms * g_ms)};
	const std::vector<std::vector<int64_t>> expected = {played, played};
	CHECK(triggers() == expected);
	run(song.client, "track.freeze", {{"tracks", {synth.track}}, {"tail", 0}});
	run(song.client, "channel.set", {{"channel", other.channel}, {"solo", true}});
	REQUIRE(song.rendered(midi).notes.empty());
	CHECK(triggers() == expected);
}

TEST_CASE("render in place renders a track's events where its delay plays them", "[integration]")
{
	const double ms = GENERATE(10.0, -10.0, -100.0, 1200.0); // the last one beyond the part's end
	const std::string mode = GENERATE("oneEvent", "separateEvents");
	INFO("delay " << ms << ", " << mode);
	Song song;
	const Added audio = song.add("audio");
	song.addAudio(audio, 1000, 0, 5000);
	const Added synth = song.add("instrument", {{"instrument", "testSynth"}});
	song.addNote(song.addPart(synth, 2400), 600, 6000, 60);
	song.delay(audio, ms);
	song.delay(synth, ms);
	const auto mix = [&] { return song.exported("mixdown.export", {{"start", 0}, {"end", 66000}}); };
	const std::vector<float> live = mix();
	const Json tracks = run(song.client, "track.renderInPlace",
		{{"tracks", {audio.track, synth.track}}, {"mode", mode}, {"sourceTracks", "mute"}, {"tail", 0}})
							.at("tracks");
	REQUIRE(tracks.size() == 2);
	std::map<Json, int64_t> starts; // by track
	const Json project = run(song.client, "project.get");
	for (const Json& event : project.at("audioEvents"))
		starts[event.at("track")] = event.at("position").get<int64_t>();
	const int64_t delay = std::llround(ms * g_ms);
	CHECK(starts.at(tracks.at(0)) == std::max<int64_t>(1000 + delay, 0));
	// The part's start for an event of its own.
	if (mode == "separateEvents")
		CHECK(starts.at(tracks.at(1)) == std::max<int64_t>(2400 + delay, 0));
	const std::vector<float> after = mix();
	CHECK(peak(after) > 0.01F);
	float difference = 0.0F;
	const size_t release = 2 * static_cast<size_t>(std::max<int64_t>(8000 + delay, 1000)); // there is no tail
	for (size_t i = 0; i < std::min(release, after.size()); ++i)
		difference = std::max(difference, std::abs(live[i] - after[i]));
	CHECK(difference < 1e-5F);
}

TEST_CASE("a delay is saved and undone, and refused where there is none and out of range", "[integration]")
{
	Song song;
	const std::string file = (song.dir.path() / "delays.dawproject").u8string();
	std::vector<Added> tracks;
	for (const char* type : {"audio", "midi", "instrument"})
	{
		tracks.push_back(song.add(type));
		CHECK(song.channel(tracks.back()).at("delay") == 0.0);
	}
	song.delay(tracks[0], -12.5);
	song.delay(tracks[1], 2000.0);
	run(song.client, "history.undo");
	CHECK(song.channel(tracks[1]).at("delay") == 0.0);
	run(song.client, "history.redo");
	run(song.client, "project.save", {{"path", file}});
	run(song.client, "project.load", {{"path", file}});
	CHECK(song.channel(tracks[0]).at("delay") == -12.5);
	CHECK(song.channel(tracks[1]).at("delay") == 2000.0);
	CHECK(song.channel(tracks[2]).at("delay") == 0.0);

	for (const double ms : {2000.5, -2000.5, 1e300})
		CHECK_THAT(reject(song.client, "channel.set", {{"channel", tracks[0].channel}, {"delay", ms}}),
			ContainsSubstring("2000"));
	const Added group = song.add("group");
	CHECK_THAT(reject(song.client, "channel.set", {{"channel", group.channel}, {"delay", 1.0}}),
		ContainsSubstring("only audio"));

	// Files from before the delay have none; one out of range gets the nearest.
	std::map<std::string, std::string> entries = gnubase::test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& channel : extension.at("project").at("channels"))
		if (channel.at("id") == tracks[0].channel)
			channel.erase("delay");
		else if (channel.at("id") == tracks[1].channel)
			channel["delay"] = 1e9;
		else if (channel.at("track") == 0)
			channel["delay"] = 5.0;
	entries["gnubase.json"] = extension.dump();
	gnubase::test::writeZip(file, entries);
	run(song.client, "project.load", {{"path", file}});
	CHECK(song.channel(tracks[0]).at("delay") == 0.0);
	CHECK(song.channel(tracks[1]).at("delay") == 2000.0);
	const Json project = run(song.client, "project.get");
	for (const Json& channel : project.at("channels"))
		if (channel.at("track") == 0)
			CHECK(channel.at("delay") == 0.0);
}

TEST_CASE("a layer plays with its source's delay and its own, also once split", "[integration]")
{
	Song song;
	const ObjectId folder = run(song.client, "layered.create").at("folder").at("id").get<ObjectId>();
	const auto source = run(song.client, "layered.list").at("layered").at(0).at("source").get<ObjectId>();
	const auto channelOf = [&](ObjectId track)
	{
		const Json project = run(song.client, "project.get");
		Added added{track, 0};
		for (const Json& item : project.at("tracks"))
			if (item.at("id") == track)
				added.channel = item.at("channel").get<ObjectId>();
		return added;
	};
	std::vector<Added> layers;
	layers.reserve(2);
	for (int i = 0; i < 2; ++i)
		layers.push_back(
			channelOf(run(song.client, "layered.addLayer", {{"folder", folder}, {"instrument", "noteProbe"}})
					.at("track")
					.at("id")
					.get<ObjectId>()));
	song.addNote(
		run(song.client, "midiPart.add", {{"track", source}, {"position", ticks(4800)}, {"length", ticks(48000)}})
			.at("part")
			.at("id")
			.get<ObjectId>(),
		0, 4800, 60);
	song.delay(channelOf(source), -150.0); // before the project's start
	song.delay(layers[1], 100.0);          // and back after it
	const auto starts = [&]
	{
		std::vector<int64_t> result;
		for (const Added& layer : layers)
		{
			const std::vector<RenderNote> notes = song.rendered(layer).notes;
			REQUIRE(notes.size() == 1);
			result.push_back(notes[0].start);
		}
		return result;
	};
	const std::vector<int64_t> expected{0, 4800 - (50 * g_ms)};
	CHECK(starts() == expected);
	run(song.client, "layered.split", {{"folder", folder}});
	CHECK(starts() == expected);
	CHECK(song.channel(layers[0]).at("delay") == -150.0);
	CHECK(song.channel(layers[1]).at("delay") == -50.0);
}

TEST_CASE("a negative delay keeps the parameter numbers and data entries at the project start", "[integration]")
{
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	const ObjectId part = song.addPart(probe, 0);
	Json controllers = Json::array();
	const auto add = [&controllers](int64_t at, int number, int value)
	{ controllers.push_back({{"position", ticks(at)}, {"number", number}, {"value", value / 127.0}}); };
	// Two registered parameters as plain control changes, each closed with the null parameter: the bend range of 12
	// semitones and the coarse tuning.
	for (const auto& [parameter, value] : {std::pair{0, 12}, std::pair{2, 70}})
		for (const auto& [number, data] : {std::pair{101, 0}, std::pair{100, parameter}, std::pair{6, value},
				 std::pair{38, 0}, std::pair{101, 127}, std::pair{100, 127}})
			add(0, number, data);
	run(song.client, "controller.add", {{"part", part}, {"controllers", controllers}});
	const auto sent = [&]
	{
		std::vector<std::pair<int, uint32_t>> result;
		for (const RenderController& controller : song.rendered(probe).controllers)
		{
			CHECK(controller.position == 0);
			result.emplace_back(controller.number, controller.value);
		}
		return result;
	};
	const auto written = sent();
	REQUIRE(written.size() == 12);
	song.delay(probe, -0.1);
	CHECK(sent() == written);
}

TEST_CASE("a note that a delay moves to the project start keeps its expression", "[integration]")
{
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	Json points = Json::array();
	for (const char* type : {"tuning", "pressure", "brightness"})
		for (const auto& [at, value] : {std::pair{0, 0.25}, std::pair{1200, 0.5}, std::pair{2400, 0.75}})
			points.push_back({{"type", type}, {"position", ticks(at)}, {"value", value}});
	run(song.client, "note.add",
		{{"part", song.addPart(probe, 0)},
			{"notes",
				{{{"position", 0}, {"length", ticks(4800)}, {"pitch", 60}, {"velocity", 0.8},
					{"expressions", points}}}}});
	const auto expressions = [&]
	{
		std::vector<std::tuple<int64_t, int, double>> result;
		for (const RenderExpression& point : song.rendered(probe).expressions)
			result.emplace_back(point.position, static_cast<int>(point.type), point.value);
		return result;
	};
	const auto written = expressions();
	REQUIRE(written.size() == 9); // and no neutral values
	song.delay(probe, -40.0);     // 1920 samples
	CHECK(song.rendered(probe).notes.at(0).end == 4800);
	CHECK(expressions() == written);
}

TEST_CASE(
	"notes of one pitch that a delay holds at the project start play in the order of their times", "[integration]")
{
	const bool parts = GENERATE(false, true);
	INFO("two parts " << parts);
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	// The long note comes later, but is drawn first.
	const ObjectId later = song.addPart(probe, 0);
	song.addNote(later, 500, 5300, 60);
	song.addNote(parts ? song.addPart(probe, 0) : later, 0, 500, 60);
	song.delay(probe, -20.0);
	const std::vector<RenderNote> notes = song.rendered(probe).notes;
	REQUIRE(notes.size() == 2);
	CHECK(notes[0].end == 500);
	CHECK(notes[1].end == 4800);
	const std::vector<float> played = song.play(0, 9600);
	CHECK(played[4799] == 1.0F);
	CHECK(played[4800] == 0.0F);
}

TEST_CASE("Attack Compensation and a delay add up before the project start holds a note", "[integration]")
{
	const double ms = GENERATE(100.0, 30.0, -20.0);
	INFO("delay " << ms);
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	const Json map = run(song.client, "articulationMap.add",
		{{"name", "Slow"}, {"groups", {"Technique"}},
			{"articulations", {{{"name", "Arco"}, {"type", "direction"}, {"group", 0}}}},
			{"slots",
				{{{"name", "Arco"}, {"attack", 50},
					{"outputs", {{{"status", "note"}, {"data1", 24}, {"data2", 100}}}}}}}});
	run(song.client, "track.set", {{"track", probe.track}, {"articulationMap", map.at("map").at("id")}});
	song.addNote(song.addPart(probe, 0), 0, 4800, 60);
	song.delay(probe, ms);
	const int64_t start = std::max<int64_t>(std::llround((ms - 50.0) * g_ms), 0);
	const std::vector<RenderNote> notes = song.rendered(probe).notes;
	REQUIRE(notes.size() == 2);
	CHECK(notes[0].keySwitch);
	CHECK(notes[0].start == std::max<int64_t>(start - 1, 0));
	CHECK(notes[1].start == start);
	CHECK(notes[1].end == start + 4800);
}

TEST_CASE("render in place mutes the source events that a delay plays in the range", "[integration]")
{
	const double ms = GENERATE(10.0, -10.0);
	const bool split = GENERATE(true, false);
	const bool frozen = GENERATE(false, true); // its freeze file has the delay
	INFO("delay " << ms << ", split " << split << ", frozen " << frozen);
	const auto delay = static_cast<int64_t>(ms) * g_ms;
	Song song;
	run(song.client, "settings.set", {{"key", "editing.rangeToolSplitsPartlySelectedEvents"}, {"value", split}});
	const Added audio = song.add("audio");
	const Added undelayed = song.add("audio");
	if (split)
	{
		song.addAudio(audio, 1000, 0, 6000);
		song.addAudio(undelayed, 1000, 9000, 6000);
	}
	else
	{
		song.addAudio(audio, 2000 - delay, 0, 2000);    // just the range
		song.addAudio(audio, 4000 - delay, 5000, 1000); // after it
		song.addAudio(audio, 1000 - delay, 7000, 1000); // before it
	}
	song.delay(audio, ms);
	const auto mix = [&] { return song.exported("mixdown.export", {{"start", 0}, {"end", 12000}}); };
	const std::vector<float> live = mix();
	if (frozen)
		run(song.client, "track.freeze", {{"tracks", {audio.track}}, {"tail", 0}});
	run(song.client, "track.renderInPlace",
		{{"tracks", {audio.track, undelayed.track}}, {"start", 2000}, {"end", 4000}, {"tail", 0},
			{"sourceEvents", "mute"}});
	if (frozen)
		run(song.client, "track.unfreeze", {{"tracks", {audio.track}}});
	CHECK(firstDifference(mix(), live) == -1);
}

TEST_CASE("render in place of a range from the project start mutes what a delay holds there", "[integration]")
{
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	song.addNote(song.addPart(probe, 0), 0, 2400, 60);
	song.delay(probe, -100.0); // the note's part ends after the range's end moved by it
	run(song.client, "track.renderInPlace",
		{{"tracks", {probe.track}}, {"start", 0}, {"end", 4800}, {"tail", 0}, {"sourceEvents", "mute"}});
	CHECK(song.rendered(probe).notes.empty());
}

TEST_CASE("render in place renders notes that a delay holds at the project start to their end", "[integration]")
{
	const double ms = GENERATE(-50.0, -200.0); // the part of 150 ms then ends at 100 ms, or before the start
	INFO("delay " << ms);
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	const Json part =
		run(song.client, "midiPart.add", {{"track", probe.track}, {"position", 0}, {"length", 7200}}).at("part");
	const auto id = part.at("id").get<ObjectId>();
	song.addNote(id, 0, 7200, 60);
	song.delay(probe, ms);
	const Json job = gnubase::test::whileHeld(song.engine, song.client, "track.renderInPlace",
		{{"tracks", {probe.track}}, {"mode", "separateEvents"}, {"tail", 0}, {"sourceTracks", "mute"}},
		[&](uint64_t /*job*/)
		{
			CHECK_THAT(reject(song.client, "event.set", {{"events", {id}}, {"mute", true}}),
				ContainsSubstring("being rendered"));
		});
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const std::vector<float> played = song.play(0, 9600);
	CHECK(played[0] == 1.0F);
	CHECK(played[7199] == 1.0F);
	CHECK(played[7200] == 0.0F);

	// A range that only the held note reaches into: its part is locked meanwhile all the same.
	run(song.client, "history.undo");
	const Json ranged = gnubase::test::whileHeld(song.engine, song.client, "track.renderInPlace",
		{{"tracks", {probe.track}}, {"start", 6000}, {"end", 7000}, {"tail", 0}},
		[&](uint64_t /*job*/)
		{
			CHECK_THAT(reject(song.client, "event.set", {{"events", {id}}, {"mute", true}}),
				ContainsSubstring("being rendered"));
		});
	CHECK(ranged.at("state") == "done");
}

TEST_CASE("a track preset has the delay, which a frozen track keeps", "[integration]")
{
	const gnubase::test::TempDir settings;
	Engine engine(gnubase::audio::makeBackends(), settings.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"inputChannels", 0}});
	run(client, "project.save", {{"path", (settings.path() / "song.dawproject").u8string()}});
	const auto add = [&client](const char* type)
	{
		const Json added = run(client, "track.add", {{"type", type}});
		return Added{added.at("track").at("id").get<ObjectId>(), added.at("channel").at("id").get<ObjectId>()};
	};
	const auto delayOf = [&client](ObjectId track)
	{
		const Json project = run(client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("track") == track)
				return channel.at("delay").get<double>();
		return -1.0;
	};
	const Added from = add("instrument");
	run(client, "channel.set", {{"channel", from.channel}, {"instrument", "testSynth"}, {"delay", 12.5}});
	run(client, "track.savePreset", {{"tracks", {from.track}}, {"name", "Late"}});
	const Added to = add("instrument");
	run(client, "track.loadPreset", {{"tracks", {to.track}}, {"name", "Late"}});
	CHECK(delayOf(to.track) == 12.5);
	const Json added = run(client, "track.addFromPreset", {{"name", "Late"}}).at("tracks");
	CHECK(delayOf(added.at(0).get<ObjectId>()) == 12.5);

	run(client, "channel.set", {{"channel", to.channel}, {"delay", 3.0}});
	const Json part = run(client, "midiPart.add", {{"track", to.track}, {"position", 0}, {"length", 48000}});
	run(client, "note.add",
		{{"part", part.at("part").at("id")},
			{"notes", {{{"position", 0}, {"length", 4800}, {"pitch", 60}, {"velocity", 0.8}}}}});
	run(client, "track.freeze", {{"tracks", {to.track}}, {"tail", 0}});
	run(client, "track.loadPreset", {{"tracks", {to.track}}, {"name", "Late"}});
	CHECK(delayOf(to.track) == 3.0);

	// So do the settings of an imported track.
	const std::string archive = (settings.path() / "late.dawproject").u8string();
	run(client, "track.export", {{"path", archive}, {"tracks", {from.track}}});
	const auto import = [&]
	{
		const Json source = run(client, "track.importSources", {{"path", archive}}).at("tracks").at(0).at("id");
		run(client, "track.import",
			{{"path", archive}, {"tracks", {source}}, {"events", false}, {"automation", false},
				{"destinations", {{{"source", source}, {"track", to.track}}}}});
	};
	import();
	CHECK(delayOf(to.track) == 3.0);
	run(client, "track.unfreeze", {{"tracks", {to.track}}});
	import();
	CHECK(delayOf(to.track) == 12.5);
}

namespace
{
	// What a track plays, whatever the order of what plays on one sample: its notes, controllers and expressions.
	Json playedBy(Song& song, const Added& track)
	{
		const RenderChannel& channel = song.rendered(track);
		std::vector<Json> notes;
		std::vector<Json> controllers;
		std::vector<Json> expressions;
		notes.reserve(channel.notes.size());
		controllers.reserve(channel.controllers.size());
		expressions.reserve(channel.expressions.size());
		for (const RenderNote& note : channel.notes)
			notes.push_back({note.start, note.end, note.pitch, note.velocity, note.channel});
		for (const RenderController& each : channel.controllers)
			controllers.push_back(
				{each.position, static_cast<int>(each.type), each.number, each.value, each.channel, each.data});
		for (const RenderExpression& each : channel.expressions)
			expressions.push_back({each.position, each.pitch, each.value});
		for (std::vector<Json>* each : {&notes, &controllers, &expressions})
			std::sort(each->begin(), each->end());
		return {{"notes", notes}, {"controllers", controllers}, {"expressions", expressions}};
	}

	// A tempo track with a jump and a ramp in the first two seconds.
	void addTempoChanges(Song& song)
	{
		run(song.client, "project.set", {{"tempoTrackActive", true}});
		run(song.client, "tempo.add", {{"position", ticks(14000)}, {"bpm", 60.0}, {"ramp", false}});
		run(song.client, "tempo.add", {{"position", ticks(60000)}, {"bpm", 170.0}, {"ramp", true}});
	}

	Json freezeModifiers(Song& song, const Added& track)
	{
		return run(song.client, "midi.freezeModifiers", {{"tracks", {track.track}}}).at("changedParts");
	}
}

namespace
{
	void checkFreezingSoundsTheSame(double ms)
	{
		const char* type = GENERATE("instrument", "midi");
		const char* base = GENERATE("linear", "musical");
		INFO("delay " << ms << ", " << type << ", " << base);
		Song song;
		const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
		const Added track = std::string(type) == "midi" ? song.add("midi", {{"output", probe.channel}}) : probe;
		run(song.client, "track.set", {{"track", track.track}, {"timeBase", base}});
		std::vector<ObjectId> parts;
		for (const int64_t position : {0, 24000}) // back to back
		{
			const int64_t length = 24000;
			const bool musical = std::string(base) == "musical";
			const auto part = run(song.client, "midiPart.add",
				{{"track", track.track}, {"position", musical ? ticks(position) : position},
					{"length", musical ? ticks(length) : length}})
								  .at("part")
								  .at("id")
								  .get<ObjectId>();
			parts.push_back(part);
			run(song.client, "note.add",
				{{"part", part},
					{"notes",
						{{{"position", 0}, {"length", ticks(900)}, {"pitch", 60}, {"velocity", 0.8}},
							{{"position", ticks(500)}, {"length", ticks(9000)}, {"pitch", 64}, {"velocity", 0.7},
								{"releaseLength", ticks(30000)},
								{"expressions",
									{{{"type", "brightness"}, {"position", ticks(700)}, {"value", 0.25}},
										{{"type", "brightness"}, {"position", ticks(12000)}, {"value", 0.75}}}}},
							// To the part's end and past it, and one that starts there and doesn't play.
							{{"position", ticks(23000)}, {"length", ticks(5000)}, {"pitch", 67}, {"velocity", 0.6}},
							{{"position", ticks(24000)}, {"length", ticks(500)}, {"pitch", 71}, {"velocity", 0.6}}}}});
			run(song.client, "controller.add",
				{{"part", part},
					{"controllers",
						{{{"position", 0}, {"number", 1}, {"value", 0.1}},
							{{"position", ticks(20000)}, {"number", 1}, {"value", 0.9}, {"curve", "ramp"},
								{"bend", 0.4}},
							{{"position", ticks(23975)}, {"number", 7}, {"value", 0.5}},
							{{"position", ticks(600)}, {"type", "polyPressure"}, {"number", 64}, {"value", 0.0}},
							{{"position", ticks(9000)}, {"type", "polyPressure"}, {"number", 64}, {"value", 1.0},
								{"curve", "ramp"}}}}});
		}
		addTempoChanges(song);
		song.delay(track, ms);
		const Json before = run(song.client, "project.get");
		const Json played = playedBy(song, track);
		const std::vector<float> samples = song.play(0, 90000);
		const std::vector<float> later = song.play(70000, 90000);
		REQUIRE(peak(samples) > 1.0F);

		CHECK(freezeModifiers(song, track) == Json(parts));
		CHECK(song.channel(track).at("delay") == 0.0);
		const Json frozen = playedBy(song, track);
		for (const char* events : {"notes", "controllers", "expressions"})
		{
			INFO(events);
			CHECK(frozen.at(events) == played.at(events));
		}
		CHECK(firstDifference(song.play(0, 90000), samples) == -1);
		CHECK(firstDifference(song.play(70000, 90000), later) == -1);
		CHECK(freezeModifiers(song, track).empty()); // nothing is left, so this adds no undo step
		run(song.client, "history.undo");
		CHECK(run(song.client, "project.get") == before);
	}
}

TEST_CASE("Freeze MIDI Modifiers writes a delay into the events, which sound the same", "[integration]")
{
	checkFreezingSoundsTheSame(GENERATE(30.0, 0.25, 1500.0));
}

TEST_CASE("Freeze MIDI Modifiers writes a negative delay into the events, which sound the same", "[integration]")
{
	checkFreezingSoundsTheSame(GENERATE(-30.0, -400.0));
}

TEST_CASE("Freeze MIDI Modifiers plays the delayed events into the modifiers and MIDI inserts", "[integration]")
{
	const double ms = GENERATE(30.0, -30.0);
	INFO("delay " << ms);
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	const ObjectId part = song.addPart(probe, 0);
	song.addNote(part, 0, 20000, 60);
	song.addNote(part, 6000, 20000, 64);
	song.delay(probe, ms);
	run(song.client, "channel.set",
		{{"channel", probe.channel}, {"modifiers", {{"transpose", 2}, {"lengthCompression", {3, 4}}}},
			{"midiInserts", {{"divider", 0}, {"slots", {{{"effect", "arpeggiator"}}}}}}});
	const std::vector<float> samples = song.play(0, 60000);
	REQUIRE(peak(samples) >= 1.0F);
	freezeModifiers(song, probe);
	CHECK(song.channel(probe).at("delay") == 0.0);
	CHECK(firstDifference(song.play(0, 60000), samples) == -1);
}

TEST_CASE("Freeze MIDI Modifiers keeps the order of the notes a delay holds at the project start", "[integration]")
{
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	const ObjectId part = song.addPart(probe, 0);
	song.addNote(part, 9000, 10000, 60); // added first, played last
	song.addNote(part, 0, 6000, 60);
	song.addNote(part, 60000, 61000, 72); // past the part's end, which gets no further than it
	run(song.client, "event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", 12000 - 48000}});
	song.delay(probe, -240.0); // 11520 samples: the part's end goes to 480, before the notes' ends
	const auto notes = [&]
	{
		std::vector<std::pair<int64_t, int64_t>> result;
		for (const RenderNote& note : song.rendered(probe).notes)
			result.emplace_back(note.start, note.end);
		return result;
	};
	const std::vector<std::pair<int64_t, int64_t>> held = {{0, 6000}, {0, 1000}};
	REQUIRE(notes() == held);
	freezeModifiers(song, probe);
	CHECK(notes() == held);
	const Json project = run(song.client, "project.get");
	const Json& frozen = project.at("midiParts").at(0);
	CHECK(frozen.at("position") == 0);
	CHECK(frozen.at("length") == 6000);
	CHECK(frozen.at("notes").size() == 3);
}

TEST_CASE("Freeze MIDI Modifiers keeps the length of what plays where a delay holds notes at the project start",
	"[integration]")
{
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	const ObjectId part = song.addPart(probe, 0);
	const auto freezesTheSame = [&](double ms, bool inserts = false)
	{
		song.delay(probe, ms);
		const Json played = playedBy(song, probe);
		const std::vector<float> samples = song.play(0, 120000);
		REQUIRE(peak(samples) >= 1.0F);
		freezeModifiers(song, probe);
		CHECK((inserts || playedBy(song, probe) == played)); // the snapshot has the notes before the inserts
		CHECK(firstDifference(song.play(0, 120000), samples) == -1);
	};
	SECTION("what an arpeggiator plays past the part's moved end")
	{
		const int64_t length = GENERATE(12000, 96000);
		run(song.client, "event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", length - 48000}});
		song.addNote(part, 1000, length, 60);
		run(song.client, "channel.set",
			{{"channel", probe.channel}, {"midiInserts", {{"divider", 0}, {"slots", {{{"effect", "arpeggiator"}}}}}}});
		freezesTheSame(-250.0, true); // 12000 samples
	}
	SECTION("a release phase of a note at the project's start, cut at the part's end")
	{
		run(song.client, "event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", 24000 - 48000}});
		run(song.client, "note.add",
			{{"part", part},
				{"notes",
					{{{"position", 0}, {"length", ticks(9000)}, {"pitch", 60}, {"velocity", 0.8},
						{"releaseLength", ticks(60000)},
						{"expressions", {{{"type", "brightness"}, {"position", ticks(40000)}, {"value", 0.25}}}}}}}});
		freezesTheSame(-30.0);
		CHECK(run(song.client, "project.get").at("midiParts").at(0).at("length") == 24000);
	}
	SECTION("notes between two samples")
	{
		Json notes = Json::array();
		for (int64_t i = 0; i < 72; ++i) // a sample is 71.68 ticks
			notes.push_back({{"position", ticks(1000) + i}, {"length", ticks(100) + 35}, {"pitch", 30 + i},
				{"velocity", 0.8}, {"expressions", {{{"type", "brightness"}, {"position", 36}, {"value", 0.25}}}}});
		run(song.client, "note.add", {{"part", part}, {"notes", notes}});
		freezesTheSame(-30.0);
	}
}

TEST_CASE("Freeze MIDI Modifiers moves muted notes with their length in time", "[integration]")
{
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	const ObjectId part = song.addPart(probe, 0);
	addTempoChanges(song);
	run(song.client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", ticks(13000)}, {"length", ticks(5000)}, {"pitch", 60}, {"velocity", 0.8}},
					{{"position", ticks(13000)}, {"length", ticks(5000)}, {"pitch", 64}, {"velocity", 0.8},
						{"mute", true}}}}});
	song.delay(probe, 100.0);
	const auto start = song.rendered(probe).notes.at(0).start;
	const auto end = song.rendered(probe).notes.at(0).end;
	// An insert that plays nothing of the muted note, which stays in the part.
	run(song.client, "channel.set",
		{{"channel", probe.channel}, {"midiInserts", {{"divider", 0}, {"slots", {{{"effect", "arpeggiator"}}}}}}});
	freezeModifiers(song, probe);
	const Json project = run(song.client, "project.get");
	for (const Json& note : project.at("midiParts").at(0).at("notes"))
		if (note.value("mute", false))
			run(song.client, "note.set", {{"part", part}, {"notes", {{{"id", note.at("id")}, {"mute", false}}}}});
	const std::vector<RenderNote>& notes = song.rendered(probe).notes;
	const auto unmuted =
		std::find_if(notes.begin(), notes.end(), [](const RenderNote& note) { return note.pitch == 64; });
	REQUIRE(unmuted != notes.end());
	CHECK(unmuted->start == start);
	CHECK(unmuted->end == end);
}

TEST_CASE("Freeze MIDI Modifiers writes a layered instrument's delay, but leaves its layers' own", "[integration]")
{
	Song song;
	const ObjectId folder = run(song.client, "layered.create").at("folder").at("id").get<ObjectId>();
	const auto source = run(song.client, "layered.list").at("layered").at(0).at("source").get<ObjectId>();
	const auto layer = run(song.client, "layered.addLayer", {{"folder", folder}, {"instrument", "noteProbe"}})
						   .at("track")
						   .at("id")
						   .get<ObjectId>();
	Added sourceTrack{source, 0};
	Added layerTrack{layer, 0};
	const Json project = run(song.client, "project.get");
	for (const Json& item : project.at("tracks"))
		for (Added* added : {&sourceTrack, &layerTrack})
			if (item.at("id") == added->track)
				added->channel = item.at("channel").get<ObjectId>();
	const auto part =
		run(song.client, "midiPart.add", {{"track", source}, {"position", ticks(24000)}, {"length", ticks(48000)}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	song.addNote(part, 700, 6000, 60);
	song.delay(sourceTrack, 20.0);
	song.delay(layerTrack, 5.0);
	const auto start = [&]
	{
		const std::vector<RenderNote> notes = song.rendered(layerTrack).notes;
		REQUIRE(notes.size() == 1);
		return notes[0].start;
	};
	REQUIRE(start() == 24700 + (25 * g_ms));
	run(song.client, "midi.freezeModifiers", {{"tracks", {source, layer}}});
	CHECK(start() == 24700 + (25 * g_ms));
	CHECK(song.channel(sourceTrack).at("delay") == 0.0);
	CHECK(song.channel(layerTrack).at("delay") == 5.0);
}

TEST_CASE("notes with a delay written into them still reset to where they were before quantizing", "[integration]")
{
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	const ObjectId part = song.addPart(probe, 24000);
	song.addNote(part, 700, 6000, 60);
	run(song.client, "quantize.apply", {{"part", part}, {"settings", {{"grid", "1/4"}}}});
	REQUIRE(song.rendered(probe).notes.at(0).start == 24000);
	song.delay(probe, 20.0);
	freezeModifiers(song, probe);
	REQUIRE(song.rendered(probe).notes.at(0).start == 24000 + (20 * g_ms));
	run(song.client, "quantize.reset", {{"part", part}});
	CHECK(song.rendered(probe).notes.at(0).start == 24700 + (20 * g_ms));
}

namespace
{
	// The notes and control changes of an exported file's last track: tick (960 to a quarter note), status byte and
	// data. A note-off's status is 0x80 and its velocity left out.
	std::vector<std::vector<int64_t>> exportedMidi(Song& song, Json options)
	{
		const std::string path = (song.dir.path() / "song.mid").u8string();
		options["path"] = path;
		options["ppq"] = 960;
		run(song.client, "midiFile.export", options);
		std::vector<std::vector<int64_t>> events;
		const midifile::File file = midifile::load(path);
		for (const midifile::Event& event : file.tracks.back().events)
			if (event.status >= 0x80 && event.status < 0xF0)
				events.push_back({event.tick, event.status & 0xF0, event.data1,
					(event.status & 0xF0) == 0x80 ? int64_t{0} : int64_t{event.data2}});
		return events;
	}
}

TEST_CASE("midiFile.export writes the events where the delay plays them, if it is asked to", "[integration]")
{
	// Twice as slow from the second quarter note on: 50 ms are 96 ticks before it and 48 after.
	const double ms = GENERATE(50.0, -50.0);
	const bool modified = GENERATE(false, true); // through the modifiers, as merge writes them
	INFO("delay " << ms << ", modified " << modified);
	Song song;
	const Added track = song.add("midi");
	run(song.client, "track.set", {{"track", track.track}, {"timeBase", "musical"}});
	run(song.client, "project.set", {{"tempoTrackActive", true}});
	run(song.client, "tempo.add", {{"position", ticks(24000)}, {"bpm", 60.0}, {"ramp", false}});
	const ObjectId part =
		run(song.client, "midiPart.add", {{"track", track.track}, {"position", 0}, {"length", ticks(96000)}})
			.at("part")
			.at("id")
			.get<ObjectId>();
	song.addNote(part, 0, 6000, 60);
	song.addNote(part, 12000, 18000, 62);
	song.addNote(part, 48000, 60000, 64);
	run(song.client, "controller.add",
		{{"part", part},
			{"controllers",
				{{{"position", 0}, {"number", 1}, {"value", 0.0}},
					{{"position", ticks(50)}, {"number", 1}, {"value", 1.0}},
					{{"position", ticks(72000)}, {"number", 1}, {"value", 0.0}}}}});
	Json options = {{"inserts", true}};
	const int64_t up = modified ? 1 : 0;
	if (modified)
		run(song.client, "channel.set", {{"channel", track.channel}, {"modifiers", {{"transpose", 1}}}});
	const std::vector<std::vector<int64_t>> written = {{0, 0xB0, 1, 0}, {0, 0x90, 60 + up, 102}, {2, 0xB0, 1, 127},
		{240, 0x80, 60 + up, 0}, {480, 0x90, 62 + up, 102}, {720, 0x80, 62 + up, 0}, {1920, 0x90, 64 + up, 102},
		{2400, 0x80, 64 + up, 0}, {2880, 0xB0, 1, 0}};
	CHECK(exportedMidi(song, options) == written);
	song.delay(track, ms);
	CHECK(exportedMidi(song, options) == written); // where they are in the project
	options["delay"] = true;
	const std::vector<std::vector<int64_t>> later = {{96, 0xB0, 1, 0}, {96, 0x90, 60 + up, 102}, {98, 0xB0, 1, 127},
		{336, 0x80, 60 + up, 0}, {576, 0x90, 62 + up, 102}, {816, 0x80, 62 + up, 0}, {1968, 0x90, 64 + up, 102},
		{2448, 0x80, 64 + up, 0}, {2928, 0xB0, 1, 0}};
	// The first note is held at the project's start, with its length, after the last controller before it.
	const std::vector<std::vector<int64_t>> earlier = {{0, 0xB0, 1, 127}, {0, 0x90, 60 + up, 102},
		{240, 0x80, 60 + up, 0}, {384, 0x90, 62 + up, 102}, {624, 0x80, 62 + up, 0}, {1872, 0x90, 64 + up, 102},
		{2352, 0x80, 64 + up, 0}, {2832, 0xB0, 1, 0}};
	CHECK(exportedMidi(song, options) == (ms > 0 ? later : earlier));
	// A range has what plays in it.
	options["range"] = {{"start", ticks(12000)}, {"end", ticks(48000)}};
	std::vector<std::vector<int64_t>> ranged = {{96, 0x90, 62 + up, 102}, {336, 0x80, 62 + up, 0}};
	if (ms < 0)
		ranged = {{1392, 0x90, 64 + up, 102}, {1440, 0x80, 64 + up, 0}}; // cut at its end
	CHECK(exportedMidi(song, options) == ranged);
}

TEST_CASE("midiFile.export writes notes that start between two samples and a delay holds at the project start",
	"[integration]")
{
	Song song;
	const Added track = song.add("midi");
	const ObjectId part = song.addPart(track, 0);
	const int64_t between = GENERATE(0, 30, 40, 70); // a sample is 71.68 ticks
	run(song.client, "note.add",
		{{"part", part},
			{"notes",
				{{{"position", ticks(1000) + between}, {"length", ticks(6000)}, {"pitch", 60}, {"velocity", 0.8}}}}});
	song.delay(track, -30.0);
	const std::vector<std::vector<int64_t>> held = {{0, 0x90, 60, 102}, {240, 0x80, 60, 0}};
	CHECK(exportedMidi(song, {{"delay", true}}) == held);
}
