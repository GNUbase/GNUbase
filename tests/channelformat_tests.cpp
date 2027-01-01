// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/fades.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/channelformat.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/graph/graph.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;

namespace
{
	// The levels of the reference's downmix tables.
	const double g_minus3 = std::pow(10.0, -3.0103 / 20.0);
	const double g_minus6 = std::pow(10.0, -6.0206 / 20.0);

	constexpr ChannelFormat g_formats[] = {ChannelFormat::Mono, ChannelFormat::Stereo, ChannelFormat::Lrc,
		ChannelFormat::Lrs, ChannelFormat::LrcLfe, ChannelFormat::LrsLfe, ChannelFormat::Lrcs, ChannelFormat::LrcsLfe,
		ChannelFormat::Quadro, ChannelFormat::QuadroLfe, ChannelFormat::Surround50, ChannelFormat::Surround51,
		ChannelFormat::Cine60, ChannelFormat::Music60, ChannelFormat::Surround70, ChannelFormat::Surround71,
		ChannelFormat::Surround502, ChannelFormat::Surround512, ChannelFormat::Surround504, ChannelFormat::Surround514,
		ChannelFormat::Surround702, ChannelFormat::Surround712, ChannelFormat::Surround704, ChannelFormat::Surround714};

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

	// The gains as rows, one per destination channel.
	std::vector<std::vector<double>> rows(ChannelFormat from, ChannelFormat to, double centerGain = g_minus3)
	{
		const std::vector<float> gains = conversionGains(from, to, centerGain);
		const auto columns = static_cast<size_t>(channelCount(from));
		REQUIRE(gains.size() == columns * static_cast<size_t>(channelCount(to)));
		std::vector<std::vector<double>> result;
		for (size_t row = 0; row * columns < gains.size(); ++row)
			result.emplace_back(gains.begin() + static_cast<std::ptrdiff_t>(row * columns),
				gains.begin() + static_cast<std::ptrdiff_t>((row + 1) * columns));
		return result;
	}

	void checkRows(const std::vector<std::vector<double>>& actual, const std::vector<std::vector<double>>& expected)
	{
		REQUIRE(actual.size() == expected.size());
		for (size_t row = 0; row < actual.size(); ++row)
		{
			INFO("destination channel " << row);
			REQUIRE(actual[row].size() == expected[row].size());
			for (size_t column = 0; column < actual[row].size(); ++column)
			{
				INFO("source channel " << column);
				CHECK(actual[row][column] == Approx(expected[row][column]).margin(1e-6));
			}
		}
	}
}

TEST_CASE("channel formats have names, a fixed speaker order and a default per channel count", "[unit]")
{
	CHECK(speakers(ChannelFormat::Surround51) ==
		std::vector<Speaker>{Speaker::L, Speaker::R, Speaker::C, Speaker::Lfe, Speaker::Ls, Speaker::Rs});
	CHECK(speakers(ChannelFormat::Surround71) ==
		std::vector<Speaker>{
			Speaker::L, Speaker::R, Speaker::C, Speaker::Lfe, Speaker::Ls, Speaker::Rs, Speaker::Sl, Speaker::Sr});
	CHECK(speakers(ChannelFormat::Mono) == std::vector<Speaker>{Speaker::M});
	CHECK(channelCount(ChannelFormat::None) == 0);
	CHECK(formatNames().size() == std::size(g_formats) + 4); // and four orders of Ambisonics
	for (const ChannelFormat format : g_formats)
	{
		INFO(formatName(format));
		CHECK(formatFromName(formatName(format)) == format);
		CHECK(channelCount(format) == static_cast<int>(speakers(format).size()));
	}
	CHECK(formatName(ChannelFormat::Surround51) == std::string("5.1"));
	CHECK(channelCount(ChannelFormat::Surround714) == 12);
	CHECK(formatFromName("3OA") == ChannelFormat::Ambisonics3);
	CHECK(channelCount(ChannelFormat::Ambisonics3) == 16);
	CHECK(formatFromName("4OA") == ChannelFormat::Ambisonics4);
	CHECK(channelCount(ChannelFormat::Ambisonics4) == 25);
	CHECK(ambisonicsOrder(ChannelFormat::Ambisonics4) == 4);
	CHECK(formatFromName("5.2") == std::nullopt);
	CHECK(defaultFormat(1) == ChannelFormat::Mono);
	CHECK(defaultFormat(2) == ChannelFormat::Stereo);
	CHECK(defaultFormat(6) == ChannelFormat::Surround51);
	CHECK(defaultFormat(8) == ChannelFormat::Surround71);
	CHECK(defaultFormat(9) == ChannelFormat::None);
}

TEST_CASE("5.1 to stereo and 7.1 to 5.1 follow the reference's downmix tables", "[unit]")
{
	// Columns: L R C LFE Ls Rs.
	checkRows(rows(ChannelFormat::Surround51, ChannelFormat::Stereo),
		{{1, 0, g_minus3, g_minus3, g_minus6, 0}, {0, 1, g_minus3, g_minus3, 0, g_minus6}});
	// Columns: L R C LFE Ls Rs Sl Sr.
	checkRows(rows(ChannelFormat::Surround71, ChannelFormat::Surround51),
		{{1, 0, 0, 0, 0, 0, g_minus3, 0}, {0, 1, 0, 0, 0, 0, 0, g_minus3}, {0, 0, 1, 0, 0, 0, 0, 0},
			{0, 0, 0, 1, 0, 0, 0, 0}, {0, 0, 0, 0, 1, 0, g_minus3, 0}, {0, 0, 0, 0, 0, 1, 0, g_minus3}});
}

TEST_CASE("other downmixes chain through the tables", "[unit]")
{
	// 7.1 to stereo is 7.1 to 5.1, then 5.1 to stereo.
	const auto first = rows(ChannelFormat::Surround71, ChannelFormat::Surround51);
	const auto second = rows(ChannelFormat::Surround51, ChannelFormat::Stereo);
	std::vector<std::vector<double>> chained(2, std::vector<double>(8, 0.0));
	for (size_t to = 0; to < 2; ++to)
		for (size_t from = 0; from < 8; ++from)
			for (size_t middle = 0; middle < 6; ++middle)
				chained[to][from] += second[to][middle] * first[middle][from];
	checkRows(rows(ChannelFormat::Surround71, ChannelFormat::Stereo), chained);

	// Without LFE, 5.0 to stereo is the 5.1 table without its LFE column.
	checkRows(rows(ChannelFormat::Surround50, ChannelFormat::Stereo),
		{{1, 0, g_minus3, g_minus6, 0}, {0, 1, g_minus3, 0, g_minus6}});
	// Stereo to mono, and from there 5.1 to mono through stereo.
	checkRows(rows(ChannelFormat::Stereo, ChannelFormat::Mono), {{g_minus3, g_minus3}});
	checkRows(rows(ChannelFormat::Surround51, ChannelFormat::Mono),
		{{g_minus3, g_minus3, 1, 1, g_minus3 * g_minus6, g_minus3 * g_minus6}});
	// A surround center splits into Ls and Rs, and they merge into it.
	checkRows(rows(ChannelFormat::Lrcs, ChannelFormat::Surround50),
		{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, g_minus3}, {0, 0, 0, g_minus3}});
	checkRows(
		rows(ChannelFormat::Quadro, ChannelFormat::Lrs), {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, g_minus3, g_minus3}});
}

TEST_CASE("mono reaches only C, or L and R at the pan law's center; stereo reaches L and R", "[unit]")
{
	checkRows(rows(ChannelFormat::Mono, ChannelFormat::Surround51), {{0}, {0}, {1}, {0}, {0}, {0}});
	checkRows(rows(ChannelFormat::Mono, ChannelFormat::Stereo, 0.5), {{0.5}, {0.5}});
	checkRows(rows(ChannelFormat::Mono, ChannelFormat::Quadro, 0.5), {{0.5}, {0.5}, {0}, {0}});
	checkRows(rows(ChannelFormat::Stereo, ChannelFormat::Surround51), {{1, 0}, {0, 1}, {0, 0}, {0, 0}, {0, 0}, {0, 0}});
	checkRows(rows(ChannelFormat::Surround51, ChannelFormat::Surround71),
		{{1, 0, 0, 0, 0, 0}, {0, 1, 0, 0, 0, 0}, {0, 0, 1, 0, 0, 0}, {0, 0, 0, 1, 0, 0}, {0, 0, 0, 0, 1, 0},
			{0, 0, 0, 0, 0, 1}, {0, 0, 0, 0, 0, 0}, {0, 0, 0, 0, 0, 0}});
}

TEST_CASE("every format converts to every other without losing a channel", "[unit]")
{
	for (const ChannelFormat from : g_formats)
		for (const ChannelFormat to : g_formats)
		{
			INFO(formatName(from) << " to " << formatName(to));
			const auto gains = rows(from, to);
			for (size_t column = 0; column < static_cast<size_t>(channelCount(from)); ++column)
			{
				double reached = 0.0;
				for (const std::vector<double>& row : gains)
				{
					CHECK(row[column] >= 0.0);
					reached += row[column];
				}
				CHECK(reached > 0.0);
			}
			if (from == to)
				for (size_t row = 0; row < gains.size(); ++row)
					for (size_t column = 0; column < gains[row].size(); ++column)
						CHECK(gains[row][column] == (row == column ? 1.0 : 0.0));
		}
	CHECK(conversionGains(ChannelFormat::None, ChannelFormat::Stereo, g_minus3).empty());
}

TEST_CASE("a 5.1 channel on a stereo bus plays the downmix; mono reaches only the center of 5.1", "[unit]")
{
	using namespace gnubase::engine::graph;
	// A 5.1 input bus feeds a 5.1 channel, which plays on a stereo output bus; a mono input bus feeds a mono channel
	// on a 5.1 output bus.
	RenderSnapshot snapshot;
	snapshot.busses = {
		{1, BusDirection::Input, ChannelFormat::Surround51, {}, -1, {}, false, 0.0, 0, {}, {}, {}, {}, {}},
		{2, BusDirection::Output, ChannelFormat::Stereo, {}, -1, {}, false, 0.0, 0, {}, {}, {}, {}, {}},
		{3, BusDirection::Input, ChannelFormat::Mono, {}, -1, {}, false, 0.0, 0, {}, {}, {}, {}, {}},
		{4, BusDirection::Output, ChannelFormat::Surround51, {}, -1, {}, false, 0.0, 0, {}, {}, {}, {}, {}}};
	RenderChannel surround;
	surround.id = 10;
	surround.format = ChannelFormat::Surround51;
	surround.input = 0;
	surround.output = {RenderTarget::Kind::Bus, 1};
	RenderChannel mono;
	mono.id = 11;
	mono.format = ChannelFormat::Mono;
	mono.input = 2;
	mono.output = {RenderTarget::Kind::Bus, 3};
	snapshot.channels = {surround, mono};

	const GraphDesc graph = describe(snapshot);
	CHECK(graph.nodes[0].format == ChannelFormat::Surround51);
	CHECK(graph.nodes[4].format == ChannelFormat::Surround51);
	const CompiledGraph compiled(graph, 48000.0, 16);
	const float levels[] = {1.0f, 2.0f, 4.0f, 8.0f, 16.0f, 32.0f}; // L R C LFE Ls Rs
	for (int c = 0; c < 6; ++c)
		for (uint32_t i = 0; i < 16; ++i)
			compiled.audio(0)[c][i] = levels[c];
	for (uint32_t i = 0; i < 16; ++i)
		compiled.audio(2)[0][i] = 0.5f;
	compiled.process(16);

	CHECK(compiled.audio(1)[0][15] == Approx(1.0 + (g_minus3 * 12.0) + (g_minus6 * 16.0)).epsilon(1e-6));
	CHECK(compiled.audio(1)[1][15] == Approx(2.0 + (g_minus3 * 12.0) + (g_minus6 * 32.0)).epsilon(1e-6));
	for (int c = 0; c < 6; ++c)
		CHECK(compiled.audio(3)[c][15] == (c == 2 ? 0.5f : 0.0f));
}

TEST_CASE("busses and channels take a format; channels pick one by their count", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json bus = run(client, "bus.add", {{"direction", "output"}, {"name", "Surround"}, {"format", "5.1"}});
	CHECK(bus.at("bus").at("format") == "5.1");
	CHECK(bus.at("bus").at("channels") == 6);
	const Json music = run(client, "bus.add", {{"direction", "output"}, {"name", "Music"}, {"format", "6.0 music"}});
	CHECK(music.at("bus").at("channels") == 6);
	CHECK(run(client, "bus.add", {{"direction", "input"}, {"name", "Mic"}, {"channels", 1}}).at("bus").at("format") ==
		"mono");

	const Json added = run(client, "track.add", {{"type", "audio"}, {"format", "LRCS"}});
	const Json& channel = added.at("channel");
	CHECK(channel.at("format") == "LRCS");
	CHECK(channel.at("channels") == 4);
	const ObjectId id = channel.at("id").get<ObjectId>();
	CHECK(run(client, "channel.set", {{"channel", id}, {"format", "7.1"}}).at("channel").at("channels") == 8);
	run(client, "history.undo"); // one step puts the format back
	CHECK(run(client, "project.get").at("channels")[0].at("format") == "LRCS");
	CHECK(run(client, "channel.set", {{"channel", id}, {"channels", 4}}).at("channel").at("format") == "quadro");
	CHECK(run(client, "track.add", {{"type", "group"}}).at("channel").at("format") == "stereo");
	CHECK(run(client, "track.add", {{"type", "midi"}}).at("channel").at("format") == "none");

	CHECK_THAT(reject(client, "track.add", {{"type", "audio"}, {"format", "5.2"}}), ContainsSubstring("format"));
	CHECK_THAT(reject(client, "track.add", {{"type", "audio"}, {"channels", 9}}), ContainsSubstring("channels"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", id}, {"format", "5.1"}, {"channels", 2}}),
		ContainsSubstring("format"));
	CHECK_THAT(reject(client, "bus.add", {{"direction", "output"}, {"name", "X"}, {"format", "none"}}),
		ContainsSubstring("format"));
}

TEST_CASE("a 5.1 track plays its downmix on the stereo output, through the engine", "[integration]")
{
	// Every device input carries the same sine; the stereo input takes the first two, the 5.1 input the next six.
	const auto render = [](const char* format)
	{
		Engine engine;
		Client client(engine);
		run(client, "audio.setDevice",
			{{"blockSize", 64}, {"inputChannels", 8}, {"captureSeconds", 1},
				{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.1}}}}}});
		const Json track = run(client, "track.add", {{"type", "audio"}, {"format", format}});
		run(client, "channel.set", {{"channel", track.at("channel").at("id")}, {"monitor", true}});
		if (std::string(format) == "5.1")
		{
			const Json bus = run(client, "bus.add", {{"direction", "input"}, {"name", "5.1 In"}, {"format", "5.1"}});
			run(client, "channel.set", {{"channel", track.at("channel").at("id")}, {"input", bus.at("bus").at("id")}});
		}
		run(client, "audio.render", {{"frames", 1000}});
		std::vector<std::vector<float>> sides;
		sides.reserve(2);
		for (int channel = 0; channel < 2; ++channel)
			sides.push_back(run(client, "audio.capture", {{"channel", channel}, {"start", 0}, {"frames", 1000}})
					.at("samples")
					.get<std::vector<float>>());
		return sides;
	};
	const std::vector<std::vector<float>> sine = render("stereo");
	const std::vector<std::vector<float>> downmix = render("5.1");
	const double level = 1.0 + (2.0 * g_minus3) + g_minus6; // L, C, LFE and Ls into the left side
	float peak = 0.0f;
	size_t wrong = 0;
	for (size_t i = 0; i < 1000; ++i)
	{
		peak = std::max(peak, std::abs(sine[0][i]));
		for (size_t side = 0; side < 2; ++side)
			if (std::abs(downmix[side][i] - (sine[side][i] * level)) > 1e-6)
				++wrong;
	}
	CHECK(peak > 0.09f);
	CHECK(wrong == 0);
}

namespace
{
	namespace fs = std::filesystem;

	// A saved project, whose media folder the split and merged files go into, and audio files to put on its tracks.
	struct MultiChannel
	{
		gnubase::test::TempDir dir;
		Engine engine;
		Client client{engine};
		fs::path media = dir.path() / "project" / "Audio";

		MultiChannel()
		{
			run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}}); // for freezing
			fs::create_directories(dir.path() / "project");
			run(client, "project.save",
				{{"path", (dir.path() / "project" / "Song.dawproject").u8string()}, {"embedMedia", false}});
		}

		// What channel c of a file holds at frame: (c + 1) / 10 plus a ramp, so that every channel can be told apart.
		static float sample(int channel, int64_t frame)
		{
			return (static_cast<float>(channel + 1) * 0.1f) + (static_cast<float>(frame) * 0.0001f);
		}

		// A clip of a new file of 1000 frames.
		ObjectId clip(const std::string& name, int channels, double sampleRate = 48000.0)
		{
			const fs::path path = dir.path() / "library" / (name + ".wav");
			fs::create_directories(path.parent_path());
			WriteOptions options;
			options.sampleFormat = SampleFormat::Float32;
			options.channels = channels;
			options.sampleRate = sampleRate;
			const auto writer = AudioFileWriter::create(path.u8string(), options);
			std::vector<float> samples;
			for (int64_t frame = 0; frame < 1000; ++frame)
				for (int c = 0; c < channels; ++c)
					samples.push_back(sample(c, frame));
			writer->write(samples.data(), 1000);
			writer->close();
			const Json added = run(client, "media.add", {{"path", path.u8string()}});
			return run(client, "clip.add", {{"media", added.at("media").at("id")}}).at("clip").at("id").get<ObjectId>();
		}

		// A linear audio track with an event of clip at 4800, from frame 100 of the clip.
		Json track(const std::string& name, const char* format, ObjectId clip, int64_t length = 500)
		{
			const Json added = run(
				client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"format", format}, {"name", name}});
			run(client, "audioEvent.add",
				{{"track", added.at("track").at("id")}, {"clip", clip}, {"position", 4800}, {"offset", 100},
					{"length", length}});
			return added;
		}

		Json get(const char* list, const Json& id)
		{
			Json found;
			const Json project = run(client, "project.get");
			for (const Json& item : project.at(list))
				if (item.at("id") == id)
					found = item;
			INFO("no " << id << " in " << list);
			REQUIRE(!found.is_null());
			return found;
		}

		Json eventsOn(const Json& track)
		{
			Json events = Json::array();
			const Json project = run(client, "project.get");
			for (const Json& event : project.at("audioEvents"))
				if (event.at("track") == track)
					events.push_back(event);
			return events;
		}

		// The names of the tracks at the top level, from top to bottom.
		std::vector<Json> topTracks()
		{
			std::vector<Json> names;
			const Json project = run(client, "project.get");
			for (const Json& track : project.at("tracks"))
				if (track.at("parent") == 0)
					names.push_back(track.at("name"));
			return names;
		}

		std::vector<float> read(const Json& mediaId)
		{
			const auto reader = AudioFileReader::open(get("media", mediaId).at("path").get<std::string>());
			std::vector<float> samples(static_cast<size_t>(reader->info().frames * reader->info().channels));
			reader->read(samples.data(), static_cast<size_t>(reader->info().frames));
			return samples;
		}
	};
}

TEST_CASE("channel.switchMonoStereo switches audio, group and effect channels between mono and stereo", "[integration]")
{
	MultiChannel song;
	for (const char* type : {"audio", "group", "effect"})
	{
		INFO(type);
		const Json channel = run(song.client, "track.add", {{"type", type}}).at("channel").at("id");
		CHECK(
			run(song.client, "channel.switchMonoStereo", {{"channel", channel}}).at("channel").at("format") == "mono");
		CHECK(song.get("channels", channel).at("format") == "mono");
		run(song.client, "channel.switchMonoStereo", {{"channel", channel}});
		CHECK(song.get("channels", channel).at("format") == "stereo");
	}
	// Other formats and other channels don't switch.
	const Json surround = run(song.client, "track.add", {{"type", "audio"}, {"format", "5.1"}});
	CHECK_THAT(reject(song.client, "channel.switchMonoStereo", {{"channel", surround.at("channel").at("id")}}),
		ContainsSubstring("mono or stereo"));
	const Json midi = run(song.client, "track.add", {{"type", "midi"}});
	CHECK_THAT(reject(song.client, "channel.switchMonoStereo", {{"channel", midi.at("channel").at("id")}}),
		ContainsSubstring("audio, group and effect"));

	// Nor does a frozen track's (reference manual p. 209).
	const Json frozen = song.track("Frozen", "stereo", song.clip("frozen", 2));
	const Json job = run(song.client, "track.freeze", {{"tracks", {frozen.at("track").at("id")}}, {"tail", 0}});
	REQUIRE(gnubase::test::waitForJob(song.client, job.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK_THAT(reject(song.client, "channel.switchMonoStereo", {{"channel", frozen.at("channel").at("id")}}),
		ContainsSubstring("frozen"));
}

TEST_CASE("track.splitToMono puts each channel of a track on a mono track of its own", "[integration]")
{
	MultiChannel song;
	const Json guitar = song.track("Guitar", "stereo", song.clip("guitar", 2));
	run(song.client, "channel.set", {{"channel", guitar.at("channel").at("id")}, {"volume", -6.0}});
	const Json result = run(song.client, "track.splitToMono", {{"tracks", {guitar.at("track").at("id")}}});
	REQUIRE(result.at("tracks").size() == 2);
	CHECK(song.topTracks() == std::vector<Json>{"Guitar", "Guitar-L", "Guitar-R"});

	// The channel settings go with them, panned hard left and right; each plays its channel of the file, split into
	// the media folder's Split folder, where the event played the file.
	for (size_t c = 0; c < 2; ++c)
	{
		INFO(c);
		const Json track = song.get("tracks", result.at("tracks")[c]);
		const Json channel = song.get("channels", track.at("channel"));
		CHECK(channel.at("format") == "mono");
		CHECK(channel.at("pan") == (c == 0 ? -1.0 : 1.0));
		CHECK(channel.at("volume") == -6.0);
		const Json events = song.eventsOn(track.at("id"));
		REQUIRE(events.size() == 1);
		CHECK(events[0].at("position") == 4800);
		CHECK(events[0].at("offset") == 100);
		CHECK(events[0].at("length") == 500);
		const Json media = song.get("clips", events[0].at("clip")).at("media");
		CHECK(song.get("media", media).at("path") ==
			(song.media / "Split" / (c == 0 ? "guitar-L.wav" : "guitar-R.wav")).u8string());
		const std::vector<float> samples = song.read(media);
		REQUIRE(samples.size() == 1000);
		CHECK(samples[123] == MultiChannel::sample(static_cast<int>(c), 123));
	}
	CHECK(song.get("channels", guitar.at("channel").at("id")).at("mute") == false);

	// One undo step.
	run(song.client, "history.undo");
	CHECK(song.topTracks() == std::vector<Json>{"Guitar"});

	// Mute Source Tracks and Delete Source Tracks.
	run(song.client, "track.splitToMono", {{"tracks", {guitar.at("track").at("id")}}, {"source", "mute"}});
	CHECK(song.get("channels", guitar.at("channel").at("id")).at("mute") == true);
	run(song.client, "history.undo");
	run(song.client, "track.splitToMono", {{"tracks", {guitar.at("track").at("id")}}, {"source", "delete"}});
	CHECK(song.topTracks() == std::vector<Json>{"Guitar-L", "Guitar-R"});
}

TEST_CASE("track.splitToMono gives the clips of a processed clip no processes, as their files hold the audio",
	"[integration]")
{
	MultiChannel song;
	const ObjectId clip = song.clip("guitar", 2);
	const Json guitar = song.track("Guitar", "stereo", clip);
	const Json job = run(song.client, "clip.addProcess",
		{{"clip", clip}, {"type", "gain"}, {"settings", {{"gain", -6.0}}}}); // plays a processed copy of the file
	REQUIRE(gnubase::test::waitForJob(song.client, job.at("job").at("id").get<uint64_t>()).at("state") == "done");
	REQUIRE(song.get("clips", clip).at("processes").size() == 1);

	const Json result = run(song.client, "track.splitToMono", {{"tracks", {guitar.at("track").at("id")}}});
	REQUIRE(result.at("tracks").size() == 2);
	for (size_t c = 0; c < 2; ++c)
	{
		INFO(c);
		const Json events = song.eventsOn(result.at("tracks")[c]);
		REQUIRE(events.size() == 1);
		const Json split = song.get("clips", events[0].at("clip"));
		CHECK(split.at("processes").empty());
		CHECK(split.at("sourceMedia") == 0);
		// The mono file has the processed audio: the channel 6 dB lower.
		const std::vector<float> samples = song.read(split.at("media"));
		REQUIRE(samples.size() == 1000);
		CHECK(samples[123] == Approx(MultiChannel::sample(static_cast<int>(c), 123) * 0.501187).margin(1e-5));
		CHECK_THAT(reject(song.client, "clip.removeProcess", {{"clip", split.at("id")}, {"all", true}}),
			ContainsSubstring("no offline processing"));
	}
}

TEST_CASE("track.splitToMono gives a mono file on a multichannel track to its first two tracks", "[integration]")
{
	MultiChannel song;
	const Json surround = song.track("Room", "5.1", song.clip("voice", 1));
	song.track("Mono", "mono", song.clip("other", 1));
	// Without tracks, it splits every multichannel track.
	const Json result = run(song.client, "track.splitToMono");
	REQUIRE(result.at("tracks").size() == 6);
	CHECK(song.topTracks() ==
		std::vector<Json>{"Room", "Room-L", "Room-R", "Room-C", "Room-LFE", "Room-Ls", "Room-Rs", "Mono"});
	const Json clip = song.eventsOn(surround.at("track").at("id"))[0].at("clip");
	for (size_t c = 0; c < 6; ++c)
	{
		INFO(c);
		const Json track = song.get("tracks", result.at("tracks")[c]);
		CHECK(song.get("channels", track.at("channel")).at("pan") == 0.0); // no stereo panner to go hard left
		const Json events = song.eventsOn(track.at("id"));
		REQUIRE(events.size() == (c < 2 ? 1U : 0U));
		if (c < 2)
			CHECK(events[0].at("clip") == clip);
	}
	CHECK_THAT(reject(song.client, "track.splitToMono", {{"tracks", {result.at("tracks")[0]}}}),
		ContainsSubstring("multichannel"));
}

TEST_CASE("track.splitToMono names the split tracks and files as nameFormat says", "[integration]")
{
	MultiChannel song;
	const Json guitar = song.track("Guitar", "stereo", song.clip("guitar", 2));
	const Json track = guitar.at("track").at("id");
	// What each new track's event plays: the media file of its clip.
	const auto splitPaths = [&song](const Json& result)
	{
		std::vector<std::string> paths;
		for (const Json& id : result.at("tracks"))
		{
			const Json events = song.eventsOn(id);
			REQUIRE(events.size() == 1);
			const Json media = song.get("clips", events[0].at("clip")).at("media");
			paths.push_back(song.get("media", media).at("path").get<std::string>());
		}
		return paths;
	};
	// The chosen format names the new tracks and the split files both (reference manual p. 211): what goes between
	// the source's name and the speaker.
	const auto check = [&song, &splitPaths](const Json& result, const std::string& separator)
	{
		CHECK(splitPaths(result) ==
			std::vector<std::string>{(song.media / "Split" / ("guitar" + separator + "L.wav")).u8string(),
				(song.media / "Split" / ("guitar" + separator + "R.wav")).u8string()});
		CHECK(song.topTracks() == std::vector<Json>{"Guitar", "Guitar" + separator + "L", "Guitar" + separator + "R"});
	};

	// The default is dash (Guitar-L, take-L.wav), as audioFile.import's Name Format.
	Json result = run(song.client, "track.splitToMono", {{"tracks", {track}}});
	check(result, "-");
	run(song.client, "history.undo");

	for (const auto& [format, separator] :
		std::vector<std::pair<std::string, std::string>>{{"underscore", "_"}, {"dot", "."}, {"space", " "}})
	{
		INFO(format);
		result = run(song.client, "track.splitToMono", {{"tracks", {track}}, {"nameFormat", format}});
		check(result, separator);
		run(song.client, "history.undo");
	}
}

TEST_CASE(
	"track.splitToMono and track.mergeToMultiChannel with newProject open a new project with only the resulting tracks",
	"[integration]")
{
	MultiChannel song;
	const Json guitar = song.track("Guitar", "stereo", song.clip("guitar", 2));
	song.track("Mono", "mono", song.clip("other", 1));
	const Json result =
		run(song.client, "track.splitToMono", {{"tracks", {guitar.at("track").at("id")}}, {"source", "newProject"}});
	REQUIRE(result.at("tracks").size() == 2);
	// The new project has only the resulting tracks, and no file.
	CHECK(song.topTracks() == std::vector<Json>{"Guitar-L", "Guitar-R"});
	CHECK(run(song.client, "project.location").at("file").is_null());
	// The split files are where they were written in the old project's media folder, and the new project plays them.
	for (size_t c = 0; c < 2; ++c)
	{
		INFO(c);
		const Json events = song.eventsOn(result.at("tracks")[c]);
		REQUIRE(events.size() == 1);
		const Json media = song.get("clips", events[0].at("clip")).at("media");
		CHECK(song.get("media", media).at("path") ==
			(song.media / "Split" / (c == 0 ? "guitar-L.wav" : "guitar-R.wav")).u8string());
	}
	// The clips and media files only the removed tracks used are gone from the pool.
	const Json project = run(song.client, "project.get");
	CHECK(project.at("clips").size() == 2);
	CHECK(project.at("media").size() == 2);
	// The new project's history starts empty.
	CHECK_THAT(reject(song.client, "history.undo", Json::object()), ContainsSubstring("nothing to undo"));

	// Merging into a new project leaves only the merged track.
	MultiChannel song2;
	const Json left = song2.track("Vox_L", "mono", song2.clip("left", 1));
	const Json right = song2.track("Vox_R", "mono", song2.clip("right", 1));
	song2.track("Click", "mono", song2.clip("click", 1));
	const Json merged = run(song2.client, "track.mergeToMultiChannel",
		{{"tracks", {left.at("track").at("id"), right.at("track").at("id")}}, {"source", "newProject"}});
	REQUIRE(merged.at("tracks").size() == 1);
	CHECK(song2.topTracks() == std::vector<Json>{"Vox"});
	CHECK(run(song2.client, "project.location").at("file").is_null());
	const Json events = song2.eventsOn(merged.at("tracks")[0]);
	REQUIRE(events.size() == 1);
	const Json media = song2.get("clips", events[0].at("clip")).at("media");
	CHECK(song2.get("media", media).at("path") == (song2.media / "Merge" / "Vox.wav").u8string());
}

TEST_CASE("track.mergeToMultiChannel merges mono tracks into multichannel tracks", "[integration]")
{
	MultiChannel song;
	const Json left = song.track("Vox_L", "mono", song.clip("left", 1), 500);
	const Json right = song.track("Vox_R", "mono", song.clip("right", 1), 600);
	run(song.client, "channel.set", {{"channel", left.at("channel").at("id")}, {"volume", -3.0}});
	const Json ids = {left.at("track").at("id"), right.at("track").at("id")};
	const Json result = run(song.client, "track.mergeToMultiChannel", {{"tracks", ids}, {"format", "stereo"}});
	REQUIRE(result.at("tracks").size() == 1);
	// The channel's suffix goes; the settings are the topmost track's.
	CHECK(song.topTracks() == std::vector<Json>{"Vox_L", "Vox_R", "Vox"});
	const Json track = song.get("tracks", result.at("tracks")[0]);
	const Json channel = song.get("channels", track.at("channel"));
	CHECK(channel.at("format") == "stereo");
	CHECK(channel.at("volume") == -3.0);

	// Events at the same position become one event of a stereo file in Merge, as long as the longer one.
	const Json events = song.eventsOn(track.at("id"));
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("position") == 4800);
	CHECK(events[0].at("offset") == 0);
	CHECK(events[0].at("length") == 600);
	const Json media = song.get("clips", events[0].at("clip")).at("media");
	CHECK(song.get("media", media).at("path") == (song.media / "Merge" / "Vox.wav").u8string());
	const std::vector<float> samples = song.read(media);
	REQUIRE(samples.size() == 1200);
	CHECK(samples[0] == MultiChannel::sample(0, 100)); // left, from the event's offset
	CHECK(samples[1] == MultiChannel::sample(0, 100)); // right: both files are mono
	CHECK(samples[999] == MultiChannel::sample(0, 599));
	CHECK(samples[1100] == 0.0f); // left has ended, right goes on
	CHECK(samples[1101] == MultiChannel::sample(0, 650));

	// Names without a channel suffix get the format.
	run(song.client, "history.undo");
	run(song.client, "track.set", {{"track", ids[0]}, {"name", "Drums"}});
	run(song.client, "track.mergeToMultiChannel", {{"tracks", ids}, {"source", "delete"}});
	CHECK(song.topTracks() == std::vector<Json>{"Drums (stereo)"});
	run(song.client, "history.undo");

	// The tracks must fill the format evenly, be mono and be on one level.
	CHECK_THAT(reject(song.client, "track.mergeToMultiChannel", {{"tracks", {ids[0]}}}), ContainsSubstring("evenly"));
	const Json stereo = song.track("Stereo", "stereo", song.clip("stereo", 2));
	CHECK_THAT(reject(song.client, "track.mergeToMultiChannel", {{"tracks", {ids[0], stereo.at("track").at("id")}}}),
		ContainsSubstring("mono"));
	const Json folder = run(song.client, "track.add", {{"type", "folder"}}).at("track").at("id");
	run(song.client, "track.move", {{"track", ids[1]}, {"parent", folder}, {"index", 0}});
	CHECK_THAT(reject(song.client, "track.mergeToMultiChannel", {{"tracks", ids}}), ContainsSubstring("level"));
}

TEST_CASE("channel.switchMonoStereo doesn't switch while recording", "[integration]")
{
	MultiChannel song;
	const Json channel = run(song.client, "track.add", {{"type", "audio"}}).at("channel").at("id");
	run(song.client, "transport.record");
	REQUIRE(run(song.client, "transport.get").at("recording") == true);
	CHECK_THAT(reject(song.client, "channel.switchMonoStereo", {{"channel", channel}}), ContainsSubstring("recording"));
	run(song.client, "transport.stop");
}

TEST_CASE("track.splitToMono and track.mergeToMultiChannel refuse what they can't convert", "[integration]")
{
	// An unsaved project has no media folder for the files.
	{
		Engine engine;
		Client client{engine};
		const Json stereo = run(client, "track.add", {{"type", "audio"}, {"format", "stereo"}});
		CHECK_THAT(reject(client, "track.splitToMono", {{"tracks", {stereo.at("track").at("id")}}}),
			ContainsSubstring("save the project first"));
		const Json left = run(client, "track.add", {{"type", "audio"}, {"format", "mono"}});
		const Json right = run(client, "track.add", {{"type", "audio"}, {"format", "mono"}});
		CHECK_THAT(reject(client, "track.mergeToMultiChannel",
					   {{"tracks", {left.at("track").at("id"), right.at("track").at("id")}}}),
			ContainsSubstring("save the project first"));
	}

	MultiChannel song;
	const Json stereo = song.track("Stereo", "stereo", song.clip("stereo", 2));
	const Json left = song.track("Vox_L", "mono", song.clip("left", 1));
	const Json right = song.track("Vox_R", "mono", song.clip("right", 1));
	const Json pair = {left.at("track").at("id"), right.at("track").at("id")};

	// Frozen tracks.
	const Json frozen = song.track("Frozen", "mono", song.clip("frozen", 1));
	const Json job = run(song.client, "track.freeze",
		{{"tracks", {stereo.at("track").at("id"), frozen.at("track").at("id")}}, {"tail", 0}});
	REQUIRE(gnubase::test::waitForJob(song.client, job.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK_THAT(reject(song.client, "track.splitToMono", {{"tracks", {stereo.at("track").at("id")}}}),
		ContainsSubstring("frozen"));
	CHECK_THAT(reject(song.client, "track.mergeToMultiChannel",
				   {{"tracks", {left.at("track").at("id"), frozen.at("track").at("id")}}}),
		ContainsSubstring("frozen"));

	// Events in audio parts.
	const Json event = song.eventsOn(right.at("track").at("id"))[0].at("id");
	run(song.client, "event.toPart", {{"events", {event}}});
	CHECK_THAT(reject(song.client, "track.mergeToMultiChannel", {{"tracks", pair}}), ContainsSubstring("audio parts"));
	run(song.client, "history.undo");

	// Warped clips: in musical mode or with free warp markers.
	const Json clip = song.eventsOn(right.at("track").at("id"))[0].at("clip");
	run(song.client, "clip.setWarp", {{"clip", clip}, {"musical", true}});
	CHECK_THAT(reject(song.client, "track.mergeToMultiChannel", {{"tracks", pair}}), ContainsSubstring("warped"));
	run(song.client, "history.undo");
	run(song.client, "clip.addWarpMarker", {{"clip", clip}, {"position", 500}});
	CHECK_THAT(reject(song.client, "track.mergeToMultiChannel", {{"tracks", pair}}), ContainsSubstring("warped"));
	run(song.client, "history.undo");

	// Clips with pitch edits.
	run(song.client, "clip.setPitchSegments",
		{{"clip", clip}, {"segments", {{{"start", 200}, {"end", 400}, {"pitch", 60}, {"shift", 1}}}}});
	CHECK_THAT(reject(song.client, "track.mergeToMultiChannel", {{"tracks", pair}}), ContainsSubstring("pitch edits"));
	run(song.client, "history.undo");

	// Clips whose track follows the chord track in Single Voice mode and moves their notes.
	run(song.client, "clip.setPitchSegments",
		{{"clip", clip}, {"segments", {{{"start", 100}, {"end", 600}, {"pitch", 62}}}}});
	run(song.client, "chord.add", {{"position", 0}, {"chord", "C"}});
	run(song.client, "chord.follow",
		{{"track", right.at("track").at("id")}, {"mode", "singleVoice"}, {"voice", "soprano"}});
	CHECK_THAT(reject(song.client, "track.mergeToMultiChannel", {{"tracks", pair}}), ContainsSubstring("pitch edits"));
	run(song.client, "history.undo");
	run(song.client, "history.undo");
	run(song.client, "history.undo");

	// Files of different sample rates at one position.
	run(song.client, "audioEvent.set", {{"event", event}, {"clip", song.clip("slow", 1, 44100.0)}});
	CHECK_THAT(reject(song.client, "track.mergeToMultiChannel", {{"tracks", pair}}), ContainsSubstring("sample rate"));
	CHECK(fs::is_empty(song.media / "Merge")); // the files written so far are gone
}

TEST_CASE("track.mergeToMultiChannel names the track after the topmost one", "[integration]")
{
	MultiChannel song;
	const Json left = song.track("Left", "mono", song.clip("left", 1));
	const Json right = song.track("Right", "mono", song.clip("right", 1));
	const Json pair = {left.at("track").at("id"), right.at("track").at("id")};
	for (const auto& [name, merged] : std::vector<std::pair<std::string, std::string>>{{"Vox (L)", "Vox"},
			 {"Vox L", "Vox"}, {"Vox_L", "Vox"}, {"Vox-L", "Vox"}, {"VOCAL", "VOCAL (stereo)"}, {"L", "L (stereo)"}})
	{
		INFO(name);
		run(song.client, "track.set", {{"track", pair[0]}, {"name", name}});
		const Json result = run(song.client, "track.mergeToMultiChannel", {{"tracks", pair}});
		CHECK(song.get("tracks", result.at("tracks")[0]).at("name") == merged);
		run(song.client, "history.undo");
	}

	// The file is named after the track, made a file name.
	run(song.client, "track.set", {{"track", pair[0]}, {"name", "Bass DI/Amp:1 L"}});
	const Json result = run(song.client, "track.mergeToMultiChannel", {{"tracks", pair}});
	const Json track = song.get("tracks", result.at("tracks")[0]);
	CHECK(track.at("name") == "Bass DI/Amp:1");
	const Json clip = song.eventsOn(track.at("id"))[0].at("clip");
	CHECK(song.get("media", song.get("clips", clip).at("media")).at("path") ==
		(song.media / "Merge" / "Bass DI_Amp_1.wav").u8string());
}

TEST_CASE("track.mergeToMultiChannel centers a split stereo track it merges back", "[integration]")
{
	MultiChannel song;
	const Json guitar = song.track("Guitar", "stereo", song.clip("guitar", 2));
	const Json split = run(song.client, "track.splitToMono", {{"tracks", {guitar.at("track").at("id")}}});
	const Json merged = run(song.client, "track.mergeToMultiChannel", {{"tracks", split.at("tracks")}});
	const Json track = song.get("tracks", merged.at("tracks")[0]);
	CHECK(track.at("name") == "Guitar");
	const Json channel = song.get("channels", track.at("channel"));
	CHECK(channel.at("format") == "stereo");
	CHECK(channel.at("pan") == 0.0);
	const Json events = song.eventsOn(track.at("id"));
	REQUIRE(events.size() == 1);
	const std::vector<float> samples = song.read(song.get("clips", events[0].at("clip")).at("media"));
	REQUIRE(samples.size() == 1000);
	CHECK(samples[0] == MultiChannel::sample(0, 100));
	CHECK(samples[1] == MultiChannel::sample(1, 100));
}

TEST_CASE("track.mergeToMultiChannel merges the events of each lane, keeping the fades they share", "[integration]")
{
	MultiChannel song;
	const Json left = song.track("Vox_L", "mono", song.clip("left", 1));
	const Json right = song.track("Vox_R", "mono", song.clip("right", 1));
	// A second take at the same position on lane 1 of each track, from frame 300 of its file.
	for (const Json& track : {left, right})
		run(song.client, "audioEvent.add",
			{{"track", track.at("track").at("id")}, {"clip", song.eventsOn(track.at("track").at("id"))[0].at("clip")},
				{"position", 4800}, {"offset", 300}, {"length", 500}, {"lane", 1}});
	// Equal volume envelopes on lane 0 of both tracks: they stay on the new event. Differing ones are calculated into
	// the new file instead (the test below).
	const Json first = song.eventsOn(left.at("track").at("id"))[0].at("id");
	const Json other = song.eventsOn(right.at("track").at("id"))[0].at("id");
	for (const Json& event : {first, other})
		run(song.client, "audioEvent.setFades",
			{{"event", event}, {"fadeIn", {{"length", 50}, {"shape", "linear"}}},
				{"fadeOut", {{"length", 70}, {"shape", "sCurve"}}}});

	const Json result = run(song.client, "track.mergeToMultiChannel",
		{{"tracks", {left.at("track").at("id"), right.at("track").at("id")}}});
	const Json events = song.eventsOn(song.get("tracks", result.at("tracks")[0]).at("id"));
	REQUIRE(events.size() == 2);
	for (const Json& event : events)
	{
		const int lane = event.at("lane").get<int>();
		INFO(lane);
		const std::vector<float> samples = song.read(song.get("clips", event.at("clip")).at("media"));
		REQUIRE(samples.size() == 1000);
		const int64_t from = lane == 0 ? 100 : 300;
		CHECK(samples[0] == MultiChannel::sample(0, from));
		CHECK(samples[1] == MultiChannel::sample(0, from));
		if (lane == 0)
		{
			CHECK(event.at("fadeIn").at("length") == 50);
			CHECK(event.at("fadeOut").at("length") == 70);
			CHECK(event.at("fadeOut").at("shape") == "sCurve");
		}
		else
		{
			CHECK(event.at("fadeIn").at("length") == 0);
		}
	}
	CHECK(events[0].at("lane") != events[1].at("lane"));
}

TEST_CASE("track.splitToMono gives the new tracks audio parts of their own", "[integration]")
{
	MultiChannel song;
	const ObjectId stereo = song.clip("stereo", 2);
	// A 5.1 track with a stereo file: its first two tracks get the file's channels, the others no event.
	const Json room = song.track("Room", "5.1", stereo);
	const Json source = room.at("track").at("id");
	const Json part =
		run(song.client, "event.toPart", {{"events", {song.eventsOn(source)[0].at("id")}}}).at("events").at(0);
	run(song.client, "event.duplicate", {{"events", {part}}, {"shared", true}});
	REQUIRE(song.eventsOn(source).size() == 2);

	const Json result = run(song.client, "track.splitToMono", {{"tracks", {source}}});
	REQUIRE(result.at("tracks").size() == 6);
	// Keep Source Tracks keeps them as they were.
	CHECK(song.eventsOn(source).size() == 2);
	for (const Json& event : song.eventsOn(source))
		CHECK(event.at("clip") == stereo);

	// An edit of the source's parts doesn't reach the new tracks', nor theirs the source's.
	const Json sourceEvent = song.eventsOn(source)[0].at("id");
	run(song.client, "audioEvent.set", {{"event", sourceEvent}, {"volume", -6.0}});
	for (size_t c = 0; c < 6; ++c)
	{
		INFO(c);
		const Json events = song.eventsOn(result.at("tracks")[c]);
		REQUIRE(events.size() == (c < 2 ? 2U : 0U));
		for (const Json& event : events)
		{
			CHECK(event.at("clip") != stereo);
			CHECK(event.at("volume") == 0.0);
			CHECK(song.get("audioParts", event.at("part")).at("shared") == 0);
		}
	}
	const Json leftEvent = song.eventsOn(result.at("tracks")[0])[0].at("id");
	run(song.client, "audioEvent.set", {{"event", leftEvent}, {"volume", -3.0}});
	for (const Json& event : song.eventsOn(source))
	{
		CHECK(event.at("clip") == stereo);
		CHECK(event.at("volume") != -3.0);
	}
}

TEST_CASE("track.splitToMono routes the new tracks to the child busses of the source's output", "[integration]")
{
	MultiChannel song;
	// A 5.1 output bus with a mono child bus per channel.
	const Json out =
		run(song.client, "bus.add", {{"direction", "output"}, {"name", "Out"}, {"format", "5.1"}}).at("bus");
	std::vector<Json> children;
	children.reserve(6);
	for (int c = 0; c < 6; ++c)
		children.push_back(
			run(song.client, "bus.add", {{"parent", out.at("id")}, {"format", "mono"}, {"parentChannels", {c}}})
				.at("bus"));
	const Json room = song.track("Room", "5.1", song.clip("room", 6));
	run(song.client, "channel.set", {{"channel", room.at("channel").at("id")}, {"output", out.at("id")}});
	const Json result = run(song.client, "track.splitToMono", {{"tracks", {room.at("track").at("id")}}});
	REQUIRE(result.at("tracks").size() == 6);
	for (size_t c = 0; c < 6; ++c)
	{
		INFO(c);
		const Json channel = song.get("channels", song.get("tracks", result.at("tracks")[c]).at("channel"));
		CHECK(channel.at("output") == children[c].at("id")); // its channel's child bus
		CHECK(channel.at("pan") == 0.0);                     // routed, not panned
	}

	// A stereo track routed to a stereo bus with child busses goes to them, too, not hard left and right.
	run(song.client, "history.undo");
	const Json stereoOut =
		run(song.client, "bus.add", {{"direction", "output"}, {"name", "Stereo Out"}, {"format", "stereo"}}).at("bus");
	const Json left =
		run(song.client, "bus.add", {{"parent", stereoOut.at("id")}, {"format", "mono"}, {"parentChannels", {0}}})
			.at("bus");
	const Json right =
		run(song.client, "bus.add", {{"parent", stereoOut.at("id")}, {"format", "mono"}, {"parentChannels", {1}}})
			.at("bus");
	const Json guitar = song.track("Guitar", "stereo", song.clip("guitar", 2));
	run(song.client, "channel.set", {{"channel", guitar.at("channel").at("id")}, {"output", stereoOut.at("id")}});
	const Json split = run(song.client, "track.splitToMono", {{"tracks", {guitar.at("track").at("id")}}});
	REQUIRE(split.at("tracks").size() == 2);
	CHECK(song.get("channels", song.get("tracks", split.at("tracks")[0]).at("channel")).at("output") == left.at("id"));
	CHECK(song.get("channels", song.get("tracks", split.at("tracks")[1]).at("channel")).at("output") == right.at("id"));
}

TEST_CASE("track.splitToMono pans the copies on a stereo child bus to their sides", "[integration]")
{
	MultiChannel song;
	// A 5.1 output bus with a stereo "Rear" child bus over Ls and Rs.
	const Json out =
		run(song.client, "bus.add", {{"direction", "output"}, {"name", "Out"}, {"format", "5.1"}}).at("bus");
	const Json rear = run(song.client, "bus.add",
		{{"parent", out.at("id")}, {"name", "Rear"}, {"format", "stereo"},
			{"parentChannels",
				{4, 5}}}).at("bus");
	const Json room = song.track("Room", "5.1", song.clip("room", 6));
	run(song.client, "channel.set", {{"channel", room.at("channel").at("id")}, {"output", out.at("id")}});
	const Json result = run(song.client, "track.splitToMono", {{"tracks", {room.at("track").at("id")}}});
	REQUIRE(result.at("tracks").size() == 6);
	// Ls and Rs go to Rear, panned hard to their side in it; the other channels have no child bus and keep the
	// source's output, centered.
	for (size_t c = 0; c < 6; ++c)
	{
		INFO(c);
		const Json channel = song.get("channels", song.get("tracks", result.at("tracks")[c]).at("channel"));
		if (c >= 4)
		{
			CHECK(channel.at("output") == rear.at("id"));
			CHECK(channel.at("pan") == (c == 4 ? -1.0 : 1.0));
		}
		else
		{
			CHECK(channel.at("output") == out.at("id"));
			CHECK(channel.at("pan") == 0.0);
		}
	}
}

TEST_CASE("track.mergeToMultiChannel gives the merged track the output bus of separate child channels", "[integration]")
{
	MultiChannel song;
	const Json out =
		run(song.client, "bus.add", {{"direction", "output"}, {"name", "Out"}, {"format", "stereo"}}).at("bus");
	const Json left =
		run(song.client, "bus.add", {{"parent", out.at("id")}, {"format", "mono"}, {"parentChannels", {0}}}).at("bus");
	const Json right =
		run(song.client, "bus.add", {{"parent", out.at("id")}, {"format", "mono"}, {"parentChannels", {1}}}).at("bus");
	const Json a = song.track("Vox_L", "mono", song.clip("left", 1));
	const Json b = song.track("Vox_R", "mono", song.clip("right", 1));
	run(song.client, "channel.set", {{"channel", a.at("channel").at("id")}, {"output", left.at("id")}});
	run(song.client, "channel.set", {{"channel", b.at("channel").at("id")}, {"output", right.at("id")}});
	const Json result = run(song.client, "track.mergeToMultiChannel",
		{{"tracks", {a.at("track").at("id"), b.at("track").at("id")}}, {"format", "stereo"}});
	CHECK(song.get("channels", song.get("tracks", result.at("tracks")[0]).at("channel")).at("output") == out.at("id"));

	// Tracks not all on separate channels of one output bus leave the merged track the topmost track's output.
	run(song.client, "history.undo");
	run(song.client, "channel.set", {{"channel", b.at("channel").at("id")}, {"output", 0}});
	const Json plain =
		run(song.client, "track.mergeToMultiChannel", {{"tracks", {a.at("track").at("id"), b.at("track").at("id")}}});
	CHECK(song.get("channels", song.get("tracks", plain.at("tracks")[0]).at("channel")).at("output") == left.at("id"));
}

TEST_CASE("track.mergeToMultiChannel calculates differing volume envelopes into the new file", "[integration]")
{
	MultiChannel song;
	const Json left = song.track("Vox_L", "mono", song.clip("left", 1), 500);
	const Json right = song.track("Vox_R", "mono", song.clip("right", 1), 500);
	const Json leftEvent = song.eventsOn(left.at("track").at("id"))[0].at("id");
	const Json rightEvent = song.eventsOn(right.at("track").at("id"))[0].at("id");
	const Json pair = {left.at("track").at("id"), right.at("track").at("id")};
	const double minus6 = std::pow(10.0, -6.0 / 20.0);

	// The left event at -6 dB, the right one at 0: the difference goes into the file, the new event stays at 0 dB.
	run(song.client, "audioEvent.set", {{"event", leftEvent}, {"volume", -6.0}});
	Json result = run(song.client, "track.mergeToMultiChannel", {{"tracks", pair}});
	Json events = song.eventsOn(song.get("tracks", result.at("tracks")[0]).at("id"));
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("volume") == 0.0);
	CHECK(events[0].at("fadeIn").at("length") == 0);
	std::vector<float> samples = song.read(song.get("clips", events[0].at("clip")).at("media"));
	REQUIRE(samples.size() == 1000);
	CHECK(samples[0] == Approx(MultiChannel::sample(0, 100) * minus6).margin(1e-6));
	CHECK(samples[1] == Approx(MultiChannel::sample(0, 100)).margin(1e-6));

	// A fade on one of them is calculated in as well.
	run(song.client, "history.undo");
	run(song.client, "audioEvent.set", {{"event", leftEvent}, {"volume", 0.0}});
	run(song.client, "audioEvent.setFades",
		{{"event", rightEvent}, {"fadeIn", {{"length", 100}, {"shape", "linear"}}}});
	result = run(song.client, "track.mergeToMultiChannel", {{"tracks", pair}});
	events = song.eventsOn(song.get("tracks", result.at("tracks")[0]).at("id"));
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("fadeIn").at("length") == 0); // baked into the file instead
	samples = song.read(song.get("clips", events[0].at("clip")).at("media"));
	REQUIRE(samples.size() == 1000);
	CHECK(samples[1] == Approx(0.0).margin(1e-6)); // the fade in's start is silent
	CHECK(samples[(2 * 99) + 1] == Approx(MultiChannel::sample(0, 199) * 0.99).margin(1e-5));
	CHECK(samples[(2 * 100) + 1] == Approx(MultiChannel::sample(0, 200)).margin(1e-6));

	// Equal envelopes stay on the new event, and the file keeps the samples as they are.
	run(song.client, "history.undo");
	run(song.client, "audioEvent.setFades", {{"event", rightEvent}, {"fadeIn", {{"length", 0}}}});
	run(song.client, "audioEvent.set", {{"event", rightEvent}, {"volume", -6.0}});
	run(song.client, "audioEvent.set", {{"event", leftEvent}, {"volume", -6.0}});
	result = run(song.client, "track.mergeToMultiChannel", {{"tracks", pair}});
	events = song.eventsOn(song.get("tracks", result.at("tracks")[0]).at("id"));
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("volume") == -6.0);
	samples = song.read(song.get("clips", events[0].at("clip")).at("media"));
	CHECK(samples[0] == MultiChannel::sample(0, 100));
	CHECK(samples[1] == MultiChannel::sample(0, 100));
}

TEST_CASE("track.mergeToMultiChannel keeps a volume curve and phase the events share", "[integration]")
{
	MultiChannel song;
	const Json left = song.track("Vox_L", "mono", song.clip("left", 1), 500);
	const Json right = song.track("Vox_R", "mono", song.clip("right", 1), 500);
	const Json leftEvent = song.eventsOn(left.at("track").at("id"))[0].at("id");
	const Json rightEvent = song.eventsOn(right.at("track").at("id"))[0].at("id");
	// Both events start 300 frames into their clips, with the same volume curve (points at the clip's frames 0
	// and 600) and the phase inverted on both: the new event plays the curve from its offset on, at the same
	// times as before the merge, and the file keeps the samples as they are. The merged file starts at the
	// events' offset, so the new event's curve starts at 0 with the curve's value at the offset.
	run(song.client, "audioEvent.set", {{"event", leftEvent}, {"offset", 300}});
	run(song.client, "audioEvent.set", {{"event", rightEvent}, {"offset", 300}});
	const std::vector<VolumePoint> clipPoints = {{0, -12.0, 0.0}, {600, 0.0, 0.0}};
	const Json points = toJson(clipPoints);
	run(song.client, "audioEvent.setVolumeCurve", {{"event", leftEvent}, {"points", points}});
	run(song.client, "audioEvent.setVolumeCurve", {{"event", rightEvent}, {"points", points}});
	run(song.client, "event.set", {{"events", {leftEvent, rightEvent}}, {"invertPhase", true}});
	const Json result = run(song.client, "track.mergeToMultiChannel",
		{{"tracks", {left.at("track").at("id"), right.at("track").at("id")}}});
	const Json events = song.eventsOn(song.get("tracks", result.at("tracks")[0]).at("id"));
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("volume") == 0.0);
	CHECK(events[0].at("invertPhase") == true);
	const Json curve = events[0].at("volumeCurve");
	REQUIRE(curve.size() == 3);
	CHECK(curve[0].at("position") == 0); // a point at the offset with the curve's value there
	CHECK(curve[0].at("volume") == Approx(volumeDb(curveGain(gainPoints(clipPoints), 300.0))).margin(1e-9));
	CHECK(curve[1].at("position") == 300); // the clip's frame 600, shifted back by the offset
	CHECK(curve[1].at("volume") == 0.0);
	const std::vector<float> samples = song.read(song.get("clips", events[0].at("clip")).at("media"));
	REQUIRE(samples.size() == 1000);
	CHECK(samples[0] == MultiChannel::sample(0, 300)); // not baked into the file: the curve stays on the event
	CHECK(samples[1] == MultiChannel::sample(0, 300));

	// Curves count as the same from their events' own offsets on: the left one starts at its clip's frame 0 with
	// a point at 100, the right one at frame 50 with its point at 150. They are not calculated into the file, and
	// the new event carries the lead's.
	run(song.client, "history.undo");
	run(song.client, "audioEvent.set", {{"event", leftEvent}, {"offset", 0}});
	run(song.client, "audioEvent.set", {{"event", rightEvent}, {"offset", 50}});
	const Json leftPoints = {{{"position", 100}, {"volume", -6.0}, {"curve", 0.0}}};
	const Json rightPoints = {{{"position", 150}, {"volume", -6.0}, {"curve", 0.0}}};
	run(song.client, "audioEvent.setVolumeCurve", {{"event", leftEvent}, {"points", leftPoints}});
	run(song.client, "audioEvent.setVolumeCurve", {{"event", rightEvent}, {"points", rightPoints}});
	run(song.client, "event.set", {{"events", {leftEvent, rightEvent}}, {"invertPhase", false}});
	const Json merged = run(song.client, "track.mergeToMultiChannel",
		{{"tracks", {left.at("track").at("id"), right.at("track").at("id")}}});
	const Json mergedEvents = song.eventsOn(song.get("tracks", merged.at("tracks")[0]).at("id"));
	REQUIRE(mergedEvents.size() == 1);
	const Json carried = mergedEvents[0].at("volumeCurve");
	REQUIRE(carried.size() == 3);
	CHECK(carried[0].at("position") == 0);
	CHECK(carried[0].at("volume") == Approx(-6.0).margin(1e-9)); // the curve's value at the lead's offset
	CHECK(carried[1].at("position") == 100);
	CHECK(carried[1].at("volume") == Approx(-6.0).margin(1e-9));
	const std::vector<float> raw = song.read(song.get("clips", mergedEvents[0].at("clip")).at("media"));
	CHECK(raw[0] == MultiChannel::sample(0, 0)); // the curves were equal from the offsets on: not baked

	// Curves that differ only before their offsets are not equal: the left one's point at the clip's frame 50,
	// the right one's at 100, both -12 dB with 0 dB at 600, and both events start at frame 300. Their values at
	// the offset differ, so the envelopes are calculated into the file.
	run(song.client, "history.undo");
	run(song.client, "audioEvent.set", {{"event", leftEvent}, {"offset", 300}});
	run(song.client, "audioEvent.set", {{"event", rightEvent}, {"offset", 300}});
	const std::vector<VolumePoint> leftClipPoints = {{50, -12.0, 0.0}, {600, 0.0, 0.0}};
	const std::vector<VolumePoint> rightClipPoints = {{100, -12.0, 0.0}, {600, 0.0, 0.0}};
	run(song.client, "audioEvent.setVolumeCurve", {{"event", leftEvent}, {"points", toJson(leftClipPoints)}});
	run(song.client, "audioEvent.setVolumeCurve", {{"event", rightEvent}, {"points", toJson(rightClipPoints)}});
	const Json baked = run(song.client, "track.mergeToMultiChannel",
		{{"tracks", {left.at("track").at("id"), right.at("track").at("id")}}});
	const Json bakedEvents = song.eventsOn(song.get("tracks", baked.at("tracks")[0]).at("id"));
	REQUIRE(bakedEvents.size() == 1);
	CHECK(bakedEvents[0].at("volume") == 0.0); // baked into the file
	CHECK(bakedEvents[0].at("volumeCurve").empty());
	const std::vector<float> bakedSamples = song.read(song.get("clips", bakedEvents[0].at("clip")).at("media"));
	REQUIRE(bakedSamples.size() == 1000);
	CHECK(bakedSamples[0] ==
		Approx(MultiChannel::sample(0, 300) * curveGain(gainPoints(leftClipPoints), 300.0)).margin(1e-6));
	CHECK(bakedSamples[1] ==
		Approx(MultiChannel::sample(0, 300) * curveGain(gainPoints(rightClipPoints), 300.0)).margin(1e-6));
}

TEST_CASE("a split stereo track's copies play their sides, not the source's chosen converter (#188)", "[integration]")
{
	// The source may choose the format converter into its 5.1 destination (pp. 831-833). Its mono copies are panned to
	// their sides (p. 210), so they keep the panner the routing gives them: the converter would put both on C.
	MultiChannel song;
	const Json guitar = song.track("Guitar", "stereo", song.clip("guitar", 2));
	const ObjectId source = guitar.at("channel").at("id").get<ObjectId>();
	const ObjectId room = run(song.client, "track.add", {{"type", "group"}, {"name", "Room"}, {"format", "5.1"}})
							  .at("channel")
							  .at("id")
							  .get<ObjectId>();
	run(song.client, "channel.set", {{"channel", source}, {"output", room}, {"channelPanner", "converter"}});
	const Json result = run(song.client, "track.splitToMono", {{"tracks", {guitar.at("track").at("id")}}});
	REQUIRE(result.at("tracks").size() == 2);
	std::vector<ObjectId> channels;
	for (const Json& id : result.at("tracks"))
		channels.push_back(song.get("tracks", id).at("channel").get<ObjectId>());
	for (size_t c = 0; c < 2; ++c)
	{
		INFO(c);
		const Json copy = song.get("channels", channels[c]);
		CHECK(copy.at("channelPanner") == "panner");
		CHECK(copy.at("pan") == (c == 0 ? -1.0 : 1.0));
	}
}
