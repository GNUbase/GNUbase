// SPDX-License-Identifier: GPL-3.0-or-later
// Bounce Selection (#2871, docs/features/bounce-selection.md): event.bounce.
#include "engine/audiofile/audiofile.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/heldjob.h"
#include "testutils/tempfolder.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	namespace fs = std::filesystem;

	std::vector<char> bytesOf(const fs::path& path)
	{
		std::ifstream file(path, std::ios::binary);
		return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	}

	std::vector<float> samplesOf(const std::string& path)
	{
		const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
		const AudioFileInfo info = reader->info();
		std::vector<float> samples(static_cast<size_t>(info.frames * info.channels));
		REQUIRE(reader->read(samples.data(), static_cast<size_t>(info.frames)) == static_cast<size_t>(info.frames));
		return samples;
	}

	// The largest difference of two renders: 0 when they are bit-identical.
	float difference(const std::vector<float>& a, const std::vector<float>& b)
	{
		REQUIRE(a.size() == b.size());
		float largest = 0.0f;
		for (size_t i = 0; i < a.size(); ++i)
			largest = std::max(largest, std::abs(a[i] - b[i]));
		return largest;
	}

	bool silent(const std::vector<float>& samples)
	{
		return std::all_of(samples.begin(), samples.end(), [](float sample) { return sample == 0.0f; });
	}

	// A saved project with a linear stereo audio track, whose fader and gain plugin aren't at 0 dB.
	class Session
	{
	public:
		Session()
		{
			run("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
			run("project.save", {{"path", (folder.path() / "song.dawproject").u8string()}});
			const Json added =
				run("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}, {"name", "Vocals"}});
			track = added.at("track").at("id").get<ObjectId>();
			channel = added.at("channel").at("id").get<ObjectId>();
			run("channel.set", {{"channel", channel}, {"volume", -3.0}});
		}

		Json run(const std::string& command, Json parameters = Json::object())
		{
			const Result result = client.call(command, std::move(parameters));
			INFO(command << " failed: " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string refused(const std::string& command, Json parameters)
		{
			const Result result = client.call(command, std::move(parameters));
			INFO(command << " succeeded: " << result.value.dump());
			REQUIRE(!result.ok());
			return result.error;
		}

		// Waits for a job and returns it.
		Json job(const std::string& command, Json parameters)
		{
			return gnubase::test::waitForJob(
				client, run(command, std::move(parameters)).at("job").at("id").get<uint64_t>());
		}

		Json bounce(const Json& events, bool replace = true)
		{
			const Json done = job("event.bounce", {{"events", events}, {"replace", replace}});
			INFO(done.dump());
			REQUIRE(done.at("state") == "done");
			return done.at("result");
		}

		// A clip of a file whose samples all differ.
		ObjectId clip(int channels = 2, int sampleRate = 48000, int frames = 6000)
		{
			gnubase::test::Audio audio;
			audio.channels = channels;
			audio.sampleRate = sampleRate;
			for (int frame = 0; frame < frames; ++frame)
				for (int c = 0; c < channels; ++c)
					audio.samples.push_back(
						(c == 0 ? 0.9f : -0.4f) * static_cast<float>(std::sin(0.013 * (frame + 1) * (c + 1))));
			files.push_back(folder.path() / ("take" + std::to_string(files.size()) + ".wav"));
			gnubase::test::writeWav(files.back(), audio);
			const Json media = run("media.add", {{"path", files.back().u8string()}}).at("media").at("id");
			return run("clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
		}

		ObjectId event(ObjectId clip, int64_t position, int64_t offset = 0, int64_t length = 0)
		{
			Json parameters = {{"track", track}, {"clip", clip}, {"position", position}, {"offset", offset}};
			if (length > 0)
				parameters["length"] = length;
			return run("audioEvent.add", parameters).at("event").at("id").get<ObjectId>();
		}

		// The main mix as a 32-bit float file's samples.
		std::vector<float> mix()
		{
			const Json done = job("mixdown.export",
				{{"folder", mixes.path().u8string()}, {"name", "mix"}, {"start", 0}, {"end", 30000},
					{"sampleFormat", "float32"}, {"conflicts", "overwrite"}});
			INFO(done.dump());
			REQUIRE(done.at("state") == "done");
			std::vector<float> samples = samplesOf(done.at("result").at("files").at(0).at("path").get<std::string>());
			REQUIRE(!silent(samples));
			return samples;
		}

		Json object(const std::string& list, const Json& id)
		{
			const Json all = run("project.get").at(list);
			const auto found =
				std::find_if(all.begin(), all.end(), [&id](const Json& item) { return item.at("id") == id; });
			INFO("there is no " << id << " in " << list);
			REQUIRE(found != all.end());
			return *found;
		}

		Json mediaOf(const Json& clip) { return object("media", object("clips", clip).at("media")); }

		size_t bouncedFiles() const
		{
			const fs::path audio = folder.path() / "Audio";
			return fs::exists(audio)
				? static_cast<size_t>(std::distance(fs::directory_iterator(audio), fs::directory_iterator()))
				: 0;
		}

		gnubase::test::TempDir folder;
		gnubase::test::TempDir mixes;
		std::vector<fs::path> files;
		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
	};
}

TEST_CASE("a bounced event sounds bit-identical to the event it replaces, and undo brings that back", "[integration]")
{
	Session s;
	const auto [channels, sampleRate] = GENERATE(std::pair(2, 48000), std::pair(1, 48000), std::pair(2, 44100));
	const bool autoFades = GENERATE(false, true);
	const bool ownFades = GENERATE(false, true);
	CAPTURE(channels, sampleRate, autoFades, ownFades);
	const Json slot =
		s.run("plugin.insert", {{"channel", s.channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	gnubase::test::waitForPlugin(s.client, slot);
	s.run("parameter.set",
		{{"channel", s.channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}}, {"value", -5.0}});
	if (autoFades)
		s.run("autoFades.set", {{"fadeIn", true}, {"fadeOut", true}, {"crossfades", true}, {"length", 20}});
	const ObjectId event = s.event(s.clip(channels, sampleRate), 1000, 500, 5000);
	s.run("audioEvent.set", {{"event", event}, {"volume", -4.5}});
	s.run("event.set", {{"events", {event}}, {"invertPhase", true}});
	s.run("audioEvent.setVolumeCurve",
		{{"event", event},
			{"points", {{{"position", 1500}, {"volume", 0.0}}, {{"position", 3500}, {"volume", -12.0}}}}});
	if (ownFades)
		s.run("audioEvent.setFades",
			{{"event", event}, {"fadeIn", {{"length", 700}, {"shape", "sCurve"}}}, {"fadeOut", {{"length", 900}}}});
	const std::vector<char> original = bytesOf(s.files.at(0));
	const Json before = s.run("project.get");
	const std::vector<float> mix = s.mix();

	const Json result = s.bounce({event});

	REQUIRE(result.at("events").size() == 1);
	const Json added = s.object("audioEvents", result.at("events").at(0));
	CHECK(added.at("clip") == result.at("clips").at(0));
	CHECK(added.at("track") == s.track);
	CHECK(added.at("position") == 1000);
	CHECK(added.at("offset") == 0);
	CHECK(added.at("volume") == 0.0);
	CHECK(added.at("fadeIn").at("length") == 0);
	CHECK(added.at("fadeOut").at("length") == 0);
	CHECK(added.at("volumeCurve").empty());
	const Json media = s.mediaOf(added.at("clip"));
	CHECK(media.at("sampleRate") == 48000);
	CHECK(media.at("channels") == channels);
	CHECK(media.at("length") == added.at("length"));
	CHECK(AudioFileReader::open(media.at("path").get<std::string>())->info().sampleFormat == SampleFormat::Float32);
	CHECK(s.run("project.get").at("audioEvents").size() == 1);
	CHECK(difference(s.mix(), mix) == 0.0f);
	CHECK(bytesOf(s.files.at(0)) == original);

	SECTION("undo")
	{
		s.run("history.undo");
		CHECK(s.run("project.get") == before);
		CHECK(difference(s.mix(), mix) == 0.0f);
	}
	SECTION("the saved project plays it alike")
	{
		const Json saved = s.run("project.get");
		s.run("project.save");
		s.run("project.load", {{"path", (s.folder.path() / "song.dawproject").u8string()}});
		CHECK(s.run("project.get").at("clips") == saved.at("clips"));
		gnubase::test::waitForPlugin(s.client, slot);
		CHECK(difference(s.mix(), mix) == 0.0f);
	}
}

TEST_CASE("events and parts of a track with a delay bounce whole and stay where they are", "[integration]")
{
	const double ms = GENERATE(20.0, -20.0); // the latter plays the event from before the project's start
	const bool part = GENERATE(false, true);
	INFO("delay " << ms << ", part " << part);
	Session session;
	Json id = session.event(session.clip(), part ? 1000 : 0);
	if (part)
		id = session.run("event.toPart", {{"events", {id}}}).at("events").at(0);
	session.run("channel.set", {{"channel", session.channel}, {"delay", ms}});
	const std::vector<float> before = session.mix();
	const Json bounced = session.bounce(Json::array({id}));
	const Json event = session.object("audioEvents", bounced.at("events").at(0));
	CHECK(event.at("position") == (part ? 1000 : 0));
	CHECK(event.at("length") == 6000);
	CHECK(difference(session.mix(), before) == 0.0f);
}

TEST_CASE("bouncing without replace only adds the clips to the pool", "[integration]")
{
	Session s;
	const ObjectId clip = s.clip();
	const ObjectId first = s.event(clip, 0, 0, 1000);
	const ObjectId second = s.event(clip, 2000, 100, 1500);
	s.run("event.set", {{"events", {first}}, {"lock", true}}); // stays as it is
	const Json before = s.run("project.get");
	const Json result = s.bounce({second, first}, false);
	CHECK(result.at("events").empty());
	REQUIRE(result.at("clips").size() == 2); // they don't touch
	const Json after = s.run("project.get");
	CHECK(after.at("audioEvents") == before.at("audioEvents"));
	CHECK(after.at("clips").size() == 3);
	CHECK(s.mediaOf(result.at("clips").at(0)).at("length") == 1000);
	CHECK(s.mediaOf(result.at("clips").at(1)).at("length") == 1500);
	s.run("history.undo");
	CHECK(s.run("project.get") == before);
}

TEST_CASE("events of a track that overlap or follow each other bounce into one file", "[integration]")
{
	Session s;
	const bool autoFades = GENERATE(false, true);
	CAPTURE(autoFades);
	if (autoFades)
		s.run("autoFades.set", {{"fadeIn", true}, {"fadeOut", true}, {"crossfades", true}, {"length", 5}});
	const ObjectId take = s.clip();
	const ObjectId other = s.clip(1);
	const ObjectId first = s.event(take, 1000, 0, 3000);
	const ObjectId second = s.event(other, 3500, 200, 2500); // overlaps, with a crossfade
	const ObjectId third = s.event(take, 6000, 1000, 1000);  // follows
	const ObjectId apart = s.event(take, 9000, 0, 1000);
	const ObjectId muted = s.event(take, 6500, 0, 200);
	s.run("event.crossfade", {{"events", {first, second}}});
	s.run("event.set", {{"events", {muted}}, {"mute", true}});
	s.run("event.set", {{"events", {second}}, {"lane", 1}});
	s.run("event.setSnapPoint", {{"events", {third}}, {"position", 6300}});
	const std::vector<float> mix = s.mix();

	const Json result = s.bounce({third, apart, first, muted, second});

	REQUIRE(result.at("events").size() == 2);
	const Json joined = s.object("audioEvents", result.at("events").at(0));
	CHECK(joined.at("position") == 1000);
	CHECK(joined.at("length") == 6000);
	CHECK(joined.at("snapPoint") == 5300);
	CHECK(joined.at("mute") == false);
	const Json alone = s.object("audioEvents", result.at("events").at(1));
	CHECK(alone.at("position") == 9000);
	CHECK(alone.at("length") == 1000);
	CHECK(s.run("project.get").at("audioEvents").size() == 2);
	CHECK(difference(s.mix(), mix) == 0.0f);
}

TEST_CASE("bouncing takes on lanes doesn't follow a lane's solo (#3371)", "[integration]")
{
	Session s;
	const ObjectId clip = s.clip();
	const Json takes = {s.event(clip, 1000, 0, 2000), s.event(clip, 1000, 3000, 2000)};
	s.run("event.set", {{"events", {takes.at(1)}}, {"lane", 1}});
	const auto bounced = [&]
	{
		const Json result = s.bounce(takes);
		REQUIRE(result.at("clips").size() == 1);
		std::vector<float> samples = samplesOf(s.mediaOf(result.at("clips").at(0)).at("path").get<std::string>());
		s.run("history.undo");
		return samples;
	};
	const std::vector<float> before = bounced();
	const std::vector<float> mix = s.mix();
	s.run("track.set", {{"track", s.track}, {"soloLanes", {0}}});
	CHECK(difference(s.mix(), mix) > 0.01f); // a mixdown does
	CHECK(difference(bounced(), before) == 0.0f);
}

TEST_CASE("the pieces of a split bounce as they play together at another sample rate too", "[integration]")
{
	Session s;
	const bool autoFades = GENERATE(false, true);
	// By its own length, the first piece ends at the split, a sample after it or a sample before it. The pieces' own
	// ends and first frames round either way too.
	const int64_t at = GENERATE(1000, 1003, 1028);
	const std::string bounced = GENERATE("both", "first", "last");
	CAPTURE(autoFades, at, bounced);
	if (autoFades)
		s.run("autoFades.set", {{"fadeIn", true}, {"fadeOut", true}, {"crossfades", true}, {"length", 20}});
	const ObjectId event = s.event(s.clip(2, 44100), 0);
	const Json last = s.run("event.split", {{"events", {event}}, {"positions", {at}}}).at("events").at(0);
	const std::vector<float> mix = s.mix();
	const auto split = static_cast<std::ptrdiff_t>(at * 2); // in the mix's samples
	const auto part = [](const std::vector<float>& samples, std::ptrdiff_t from, std::ptrdiff_t to)
	{ return std::vector<float>(samples.begin() + from, samples.begin() + to); };
	const auto end = static_cast<std::ptrdiff_t>(mix.size());

	if (bounced == "both")
	{
		CHECK(s.bounce({event, last}).at("events").size() == 1);
		CHECK(s.run("project.get").at("audioEvents").size() == 1);
		CHECK(difference(s.mix(), mix) == 0.0f);
	}
	else if (bounced == "first")
	{
		// The piece that stays plays as it does without the other one.
		s.run("event.remove", {{"events", {event}}});
		const std::vector<float> alone = s.mix();
		s.run("history.undo");
		const Json added = s.bounce({event}).at("events").at(0);
		CHECK(s.object("audioEvents", added).at("length") == at);
		const std::vector<float> after = s.mix();
		CHECK(difference(part(after, 0, split), part(mix, 0, split)) == 0.0f);
		CHECK(difference(part(after, split, end), part(alone, split, end)) == 0.0f);
	}
	else
	{
		const Json added = s.bounce(Json::array({last})).at("events").at(0);
		CHECK(s.object("audioEvents", added).at("position") == at);
		// No silent sample before the bounced piece. An auto fade out of the other one can end a sample or two later.
		CHECK(difference(s.mix(), mix) <= (autoFades ? 2e-3f : 0.0f));
	}
}

TEST_CASE("a piece of a split in an audio part of its own bounces up to the next piece", "[integration]")
{
	Session s;
	const std::string timeBase = GENERATE("linear", "musical");
	// By its own length, and so by its part's end, the first piece ends at the split, a sample after it or a sample
	// before it. Playback has it end at the split.
	const int64_t at = GENERATE(1000, 1003, 1028);
	const std::string bounced = GENERATE("last", "part", "event");
	CAPTURE(timeBase, at, bounced);
	s.run("track.set", {{"track", s.track}, {"timeBase", timeBase}});
	const ObjectId first = s.event(s.clip(2, 44100), 0);
	const Json last = s.run("event.split", {{"events", {first}}, {"positions", {at}}}).at("events").at(0);
	const Json part = s.run("event.toPart", {{"events", {first}}}).at("events").at(0);
	const Json before = s.run("project.get");
	const std::vector<float> mix = s.mix();

	if (bounced == "last")
	{
		s.bounce(Json::array({last}));
		CHECK(difference(s.mix(), mix) == 0.0f);
		// The piece that stays gets the clip frame it lacks, not the rest of the clip.
		const Json length = s.object("audioEvents", first).at("length");
		CHECK(length.get<int64_t>() - static_cast<int64_t>(std::floor(static_cast<double>(at) * 44100 / 48000)) <= 1);
	}
	else
	{
		// The piece that stays plays as it does without the other one.
		s.run("event.remove", {{"events", {part}}});
		const std::vector<float> alone = s.mix();
		s.run("history.undo");
		const Json added = s.bounce(Json::array({bounced == "part" ? part : Json(first)})).at("events").at(0);
		CHECK(s.object("audioEvents", added).at("part") == (bounced == "part" ? Json(0) : part));
		const std::vector<float> after = s.mix();
		const auto split = static_cast<std::ptrdiff_t>(at * 2); // in the mix's samples
		CHECK(std::equal(after.begin(), after.begin() + split, mix.begin()));
		CHECK(std::equal(after.begin() + split, after.end(), alone.begin() + split, alone.end()));
	}
	s.run("history.undo");
	CHECK(s.run("project.get") == before);
}

TEST_CASE("an event of another sample rate that its audio part cuts bounces up to the part's end", "[integration]")
{
	Session s;
	const int64_t length = GENERATE(5000, 5001, 5002, 5003);
	const bool whole = GENERATE(false, true);
	CAPTURE(length, whole);
	const ObjectId event = s.event(s.clip(2, 44100), 0);
	const Json part = s.run("event.toPart", {{"events", {event}}}).at("events").at(0);
	const int64_t delta = length - s.object("audioParts", part).at("length").get<int64_t>();
	s.run("event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", delta}});
	REQUIRE(s.object("audioParts", part).at("length") == length);
	const std::vector<float> mix = s.mix();
	const Json added = s.bounce(Json::array({whole ? part : s.run("project.get").at("audioEvents").at(0).at("id")}));
	CHECK(s.object("audioEvents", added.at("events").at(0)).at("length") == length);
	CHECK(difference(s.mix(), mix) == 0.0f);
}

TEST_CASE("an event bounced in one shared copy of an audio part is bounced in the others", "[integration]")
{
	Session s;
	const ObjectId clip = s.clip();
	const ObjectId first = s.event(clip, 1000, 0, 2000);
	// After the first event, or over its second half: there the bounced event stays behind it in every copy.
	const ObjectId second = s.event(clip, GENERATE(4000, 2000), 500, 3000);
	s.run("audioEvent.set", {{"event", first}, {"volume", -6.0}});
	const Json part = s.run("event.toPart", {{"events", {first, second}}}).at("events").at(0);
	const Json copy = s.run("event.duplicate", {{"events", {part}}, {"shared", true}}).at("events").at(0);
	const Json bounced = GENERATE(false, true) ? copy : part; // the copy was added last
	CAPTURE(bounced);
	const auto eventsIn = [&s](const Json& id)
	{
		std::vector<Json> events;
		const Json project = s.run("project.get");
		for (const Json& event : project.at("audioEvents"))
			if (event.at("part") == id)
				events.push_back(event);
		return events;
	};
	const std::vector<Json> inPart = eventsIn(bounced);
	const auto quiet =
		std::find_if(inPart.begin(), inPart.end(), [](const Json& event) { return event.at("volume") == -6.0; });
	REQUIRE(quiet != inPart.end());
	const Json before = s.run("project.get");
	const std::vector<float> mix = s.mix();

	const Json result = s.bounce(Json::array({quiet->at("id")}));

	REQUIRE(result.at("events").size() == 1);
	CHECK(s.object("audioEvents", result.at("events").at(0)).at("part") == bounced);
	for (const Json& id : {part, copy})
	{
		const std::vector<Json> events = eventsIn(id);
		CHECK(events.size() == 2);
		CHECK(std::count_if(events.begin(), events.end(),
				  [&result](const Json& event) { return event.at("clip") == result.at("clips").at(0); }) == 1);
	}
	CHECK(difference(s.mix(), mix) == 0.0f);
	s.run("history.undo");
	CHECK(s.run("project.get") == before);
}

TEST_CASE("a sample edit at an end of a bounced clip brings the auto fade there back", "[integration]")
{
	Session s;
	s.run("autoFades.set", {{"fadeIn", true}, {"fadeOut", true}, {"crossfades", true}, {"length", 20}});
	const Json bounced = s.bounce({s.event(s.clip(), 1000)});
	const Json event = bounced.at("events").at(0);
	const Json clip = bounced.at("clips").at(0);
	const auto [start, end, fadedIn, fadedOut] = GENERATE(std::tuple(0, 2050, false, true),
		std::tuple(2000, 3000, true, true), std::tuple(3950, 6000, true, false), std::tuple(0, 10, false, true));
	const bool draw = end == 10;
	CAPTURE(start, end);
	Json parameters = {{"event", event}, {"operation", draw ? "draw" : "delete"}, {"start", start}, {"end", end}};
	if (draw)
	{
		parameters["channel"] = 0;
		parameters["samples"] = std::vector<float>(10, 0.5f);
	}
	const Json done = s.job("sampleEditor.process", parameters);
	INFO(done.dump());
	REQUIRE(done.at("state") == "done");

	const Json edited = s.object("clips", clip);
	CHECK(edited.value("fadedIn", false) == fadedIn);
	CHECK(edited.value("fadedOut", false) == fadedOut);
	const auto length = s.object("audioEvents", event).at("length").get<size_t>();
	const std::vector<float> mix = s.mix();
	CHECK(std::abs(mix.at(size_t{2} * 1000)) < 0.01f);
	CHECK(std::abs(mix.at(2 * (1000 + length - 1))) < 0.01f);
}

TEST_CASE("an audio part bounces into one event as long as the part", "[integration]")
{
	Session s;
	const ObjectId clip = s.clip();
	const ObjectId first = s.event(clip, 1000, 0, 2000);
	const ObjectId second = s.event(clip, 5000, 500, 3000);
	s.run("audioEvent.setFades", {{"event", second}, {"fadeOut", {{"length", 2000}}}});
	const Json part = s.run("event.toPart", {{"events", {first, second}}}).at("events").at(0);
	s.run("event.set", {{"events", {part}}, {"name", "Chorus"}});
	s.run("event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", -1000}}); // cuts the fade
	const Json before = s.run("project.get");
	const std::vector<float> mix = s.mix();

	const Json result = s.bounce(Json::array({part}));

	REQUIRE(result.at("events").size() == 1);
	const Json event = s.object("audioEvents", result.at("events").at(0));
	CHECK(event.at("position") == 1000);
	CHECK(event.at("length") == 6000);
	CHECK(event.at("part") == 0);
	CHECK(event.at("name") == "Chorus");
	const Json after = s.run("project.get");
	CHECK(after.at("audioParts").empty());
	CHECK(after.at("audioEvents").size() == 1);
	CHECK(difference(s.mix(), mix) == 0.0f);
	s.run("history.undo");
	CHECK(s.run("project.get") == before);

	SECTION("an event of the part stays in it")
	{
		const Json inPart = s.bounce({second});
		const Json bounced = s.object("audioEvents", inPart.at("events").at(0));
		CHECK(bounced.at("part") == part);
		CHECK(bounced.at("position") == 5000);
		CHECK(bounced.at("length") == 2000); // what the part shows
		CHECK(difference(s.mix(), mix) == 0.0f);
	}
	SECTION("a muted part makes a muted event with its audio")
	{
		s.run("event.set", {{"events", {part}}, {"mute", true}});
		const Json muted = s.bounce(Json::array({part})).at("events").at(0);
		CHECK(s.object("audioEvents", muted).at("mute") == true);
		s.run("event.set", {{"events", {muted}}, {"mute", false}});
		CHECK(difference(s.mix(), mix) == 0.0f);
	}
}

TEST_CASE("a bounced event or part stays in its group", "[integration]")
{
	Session s;
	const ObjectId clip = s.clip();
	const ObjectId event = s.event(clip, 0, 0, 2000);
	const ObjectId adjoining = s.event(clip, 2000, 0, 2000); // bounces into the first one's file, but isn't grouped
	const ObjectId inPart = s.event(clip, 10000, 0, 2000);
	const Json part = s.run("event.toPart", {{"events", {inPart}}}).at("events").at(0);
	const Json group = s.run("event.group", {{"events", {event, part}}}).at("group");

	const Json added = s.bounce({event, adjoining, part}).at("events");

	REQUIRE(added.size() == 2);
	for (const Json& id : added)
		CHECK(s.object("audioEvents", id).at("group") == group);
}

TEST_CASE("a bounced event keeps crossfading with the events that stay", "[integration]")
{
	Session s;
	const bool automatic = GENERATE(false, true);
	CAPTURE(automatic);
	const ObjectId clip = s.clip();
	const ObjectId before = s.event(clip, 1000, 0, 3000);
	const ObjectId event = s.event(clip, 3000, 1000, 4000);
	const ObjectId after = s.event(clip, 6000, 500, 3000);
	s.run("audioEvent.set", {{"event", event}, {"volume", -6.0}});
	if (automatic)
		s.run("autoFades.set", {{"fadeIn", true}, {"fadeOut", true}, {"crossfades", true}, {"length", 15}});
	else
		s.run("event.crossfade", {{"events", {before, event, after}}});
	const std::vector<float> mix = s.mix();

	const Json added = s.object("audioEvents", s.bounce({event}).at("events").at(0));

	if (!automatic)
	{
		CHECK(added.at("crossfade").at("from") == before);
		CHECK(s.object("audioEvents", after).at("crossfade").at("from") == added.at("id"));
	}
	// The volume is in the file and the crossfade isn't, so the product rounds twice.
	CHECK(difference(s.mix(), mix) < 1e-6f);
}

TEST_CASE("a bounced file is in the project's root key and isn't transposed again", "[integration]")
{
	Session s;
	const bool events = GENERATE(false, true);
	CAPTURE(events);
	const ObjectId event = s.event(s.clip(1), 1000);
	s.run("project.set", {{"rootKey", "D"}});
	s.run("audioEvent.set", {{"event", event}, {"rootKey", "C"}, {"transpose", 1}});
	if (events)
		s.run("transpose.add", {{"position", 0}, {"value", 2}});
	const std::vector<float> mix = s.mix();
	const Json added = s.object("audioEvents", s.bounce({event}).at("events").at(0));
	CHECK(added.at("rootKey") == "D");
	CHECK(added.at("transpose") == 0);
	CHECK(added.at("globalTranspose") == (events ? "independent" : "follow"));
	CHECK(difference(s.mix(), mix) == 0.0f);
}

TEST_CASE("a project made in a folder bounces into it before its first save", "[integration]")
{
	Session s;
	const gnubase::test::TempDir made;
	s.run("project.new", {{"folder", made.path().u8string()}});
	s.track = s.run("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}})
				  .at("track")
				  .at("id")
				  .get<ObjectId>();
	const Json bounced = s.bounce({s.event(s.clip(), 1000)});
	const std::string file = s.object("media", bounced.at("media").at(0)).at("path").get<std::string>();
	CHECK(fs::equivalent(fs::u8path(file).parent_path(), made.path() / "Audio"));
	CHECK(s.bouncedFiles() == 0); // none in the folder of the project before
}

TEST_CASE("event.bounce refuses what it can't bounce", "[unit]")
{
	Session s;
	const ObjectId event = s.event(s.clip(), 1000);
	const auto refused = [&s](const Json& events, bool replace = true)
	{ return s.refused("event.bounce", {{"events", events}, {"replace", replace}}); };
	CHECK_THAT(refused(Json::array()), ContainsSubstring("must not be empty"));
	CHECK_THAT(refused({event, event}), ContainsSubstring("named twice"));
	CHECK_THAT(refused({s.track}), ContainsSubstring("no audio event or audio part"));
	s.run("event.set", {{"events", {event}}, {"lock", true}});
	CHECK_THAT(refused({event}), ContainsSubstring("is locked"));
	s.run("event.set", {{"events", {event}}, {"lock", false}});
	s.run("track.set", {{"track", s.track}, {"lock", true}});
	CHECK_THAT(refused({event}), ContainsSubstring("is locked"));
	s.run("track.set", {{"track", s.track}, {"lock", false}});
	const Json part = s.run("event.toPart", {{"events", {event}}}).at("events").at(0);
	CHECK_THAT(refused({part, event}), ContainsSubstring("bounced as a whole"));
	const Json empty =
		s.run("audioPart.add", {{"track", s.track}, {"position", 20000}, {"length", 1000}}).at("part").at("id");
	CHECK_THAT(refused(Json::array({empty})), ContainsSubstring("no events that play"));
	s.run("track.set", {{"track", s.track}, {"enabled", false}});
	CHECK_THAT(refused(Json::array({part})), ContainsSubstring("is disabled"));
	CHECK_THAT(s.refused("event.finishBounce", {{"token", 1}, {"files", Json::array()}}),
		ContainsSubstring("only a bounce job"));
	CHECK(s.bouncedFiles() == 0);
}

TEST_CASE("a cancelled or overtaken bounce changes nothing and leaves no file", "[integration]")
{
	Session s;
	const bool cancel = GENERATE(false, true);
	CAPTURE(cancel);
	const ObjectId event = s.event(s.clip(), 1000);
	gnubase::test::HeldJob held(s.engine, "event.bounce");
	const Json job = s.run("event.bounce", {{"events", {event}}, {"replace", true}}).at("job").at("id");
	REQUIRE(held.waitUntilHeld());
	if (cancel)
		s.run("job.cancel", {{"job", job}});
	else
		s.run("audioEvent.set", {{"event", event}, {"volume", -1.0}});
	const Json before = s.run("project.get");
	held.release();
	const Json done = gnubase::test::waitForJob(s.client, job.get<uint64_t>());
	CHECK(done.at("state") == (cancel ? "cancelled" : "failed"));
	if (!cancel)
		CHECK_THAT(done.at("error").get<std::string>(), ContainsSubstring("project changed meanwhile"));
	CHECK(s.run("project.get") == before);
	CHECK(s.bouncedFiles() == 0);
}

TEST_CASE("an event bounces whole while an editor's track loop is on", "[integration]")
{
	Session s;
	s.run("project.set", {{"length", 4.0}});
	s.run("autoFades.set", {{"fadeIn", false}, {"fadeOut", false}, {"crossfades", false}});
	const ObjectId event = s.event(s.clip(2, 48000, 30000), 0, 0, 24000);
	const ObjectId part = s.run("event.toPart", {{"events", {event}}}).at("events").at(0).get<ObjectId>();
	s.run("editor.open", {{"editor", "window"}, {"parts", {part}}});
	s.run("editor.set",
		{{"editor", "window"}, {"trackLoop", true}, {"trackLoopStart", 0},
			{"trackLoopEnd", gnubase::time::g_ticksPerQuarter / 2}}); // 0.25 s: the loop cuts the event into four
	const std::vector<float> mix = s.mix();
	const Json bounced = s.bounce({event});
	REQUIRE(bounced.at("events").size() == 1);
	const Json added = s.object("audioEvents", bounced.at("events").at(0));
	CHECK(added.at("position") == 0);
	CHECK(added.at("length") == 24000);
	CHECK(difference(s.mix(), mix) == 0.0f);
}
