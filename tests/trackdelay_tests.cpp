// SPDX-License-Identifier: GPL-3.0-or-later
// Track delay (#2930, docs/features/playback.md): channel.set's delay plays a track's events later or earlier.
#include "engine/audiofile/audiofile.h"
#include "engine/document/document.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::ticks;

namespace
{
	constexpr int64_t g_ms = 48; // samples at 48 kHz

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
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
			run(client, "audio.setDevice", {{"blockSize", blockSize}, {"inputChannels", 0}, {"captureSeconds", 2}});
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
			run(client, "audio.render", {{"frames", frames}});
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

TEST_CASE("a delay is the same time at any tempo", "[integration]")
{
	Song song;
	const Added probe = song.add("instrument", {{"instrument", "noteProbe"}});
	const ObjectId part = song.addPart(probe, 0);
	song.addNote(part, 0, 12000, 60);
	song.addNote(part, 24000, 36000, 64);
	run(song.client, "tempo.add", {{"position", ticks(24000)}, {"bpm", 60.0}});
	const std::vector<RenderNote> before = song.rendered(probe).notes;
	song.delay(probe, 100.0);
	const std::vector<RenderNote> after = song.rendered(probe).notes;
	REQUIRE(before.size() == 2);
	REQUIRE(after.size() == 2);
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
