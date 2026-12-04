// SPDX-License-Identifier: GPL-3.0-or-later
// Audio file import (#92): audioFile.import puts audio files on tracks as events, copying, converting and splitting
// them on the way as the import options say. audioCd.import (#479) copies CD tracks from a fake drive and imports them.
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/resampler.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "platform/cd/drive.h"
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
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
namespace test = gnubase::test;
namespace fs = std::filesystem;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::waitForJob;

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

	std::string utf8(const fs::path& path)
	{
		return path.u8string();
	}

	std::string dataFile(const char* name)
	{
		return utf8(fs::path(GNUBASE_TEST_DATA_DIR) / name);
	}

	// A different ramp per channel, so that every channel and frame can be told apart.
	std::vector<float> rampSamples(int channels, int64_t frames)
	{
		std::vector<float> samples(static_cast<size_t>(frames) * static_cast<size_t>(channels));
		for (int64_t frame = 0; frame < frames; ++frame)
			for (int channel = 0; channel < channels; ++channel)
				samples[(static_cast<size_t>(frame) * static_cast<size_t>(channels)) + static_cast<size_t>(channel)] =
					(static_cast<float>(channel + 1) * 0.1f) + (static_cast<float>(frame % 100) * 0.001f);
		return samples;
	}

	void writeFile(const fs::path& path, int64_t frames, int channels = 2, double sampleRate = 48000.0,
		AudioFormat format = AudioFormat::Wav, SampleFormat sampleFormat = SampleFormat::Float32,
		Rf64 rf64 = Rf64::Auto)
	{
		fs::create_directories(path.parent_path());
		WriteOptions options;
		options.format = format;
		options.sampleFormat = sampleFormat;
		options.sampleRate = sampleRate;
		options.channels = channels;
		options.rf64 = rf64;
		const auto writer = AudioFileWriter::create(utf8(path), options);
		const std::vector<float> samples = rampSamples(channels, frames);
		writer->write(samples.data(), static_cast<size_t>(frames));
		writer->close();
	}

	// A Wave64 file of 16-bit mono PCM at 48 kHz, which AudioFileWriter doesn't write: a riff GUID with the file's
	// size, the wave GUID, and fmt and data chunks, each a GUID and a 64-bit size that counts the chunk's 24-byte
	// header, padded to 8 bytes.
	void writeWave64(const fs::path& path, int64_t frames)
	{
		std::vector<uint8_t> bytes;
		const auto integer = [&bytes](uint64_t value, unsigned size)
		{
			for (unsigned i = 0; i < size; ++i)
				bytes.push_back(static_cast<uint8_t>(value >> (8U * i)));
		};
		const auto guid = [&bytes](const char* fourcc, bool riff)
		{
			static constexpr uint8_t riffTail[12] = {0x2e, 0x91, 0xcf, 0x11, 0xa5, 0xd6, 0x28, 0xdb, 0x04, 0xc1, 0, 0};
			static constexpr uint8_t tail[12] = {
				0xf3, 0xac, 0xd3, 0x11, 0x8c, 0xd1, 0x00, 0xc0, 0x4f, 0x8e, 0xdb, 0x8a};
			bytes.insert(bytes.end(), fourcc, fourcc + 4);
			bytes.insert(bytes.end(), riff ? std::begin(riffTail) : std::begin(tail),
				riff ? std::end(riffTail) : std::end(tail));
		};
		const auto dataSize = static_cast<uint64_t>(frames) * 2;
		const uint64_t padding = (8 - (dataSize % 8)) % 8;
		guid("riff", true);
		integer(40 + 40 + 24 + dataSize + padding, 8);
		guid("wave", false);
		guid("fmt ", false);
		integer(24 + 16, 8);
		integer(1, 2); // PCM
		integer(1, 2); // channels
		integer(48000, 4);
		integer(96000, 4); // bytes per second
		integer(2, 2);     // bytes per frame
		integer(16, 2);    // bits per sample
		guid("data", false);
		integer(24 + dataSize, 8);
		for (int64_t frame = 0; frame < frames; ++frame)
			integer(static_cast<uint64_t>((frame % 100) * 100), 2);
		bytes.resize(bytes.size() + padding);
		std::ofstream(path, std::ios::binary)
			.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	}

	std::vector<float> readAll(const std::string& path)
	{
		const auto reader = AudioFileReader::open(path);
		const auto channels = static_cast<size_t>(reader->info().channels);
		std::vector<float> samples(static_cast<size_t>(reader->info().frames) * channels);
		samples.resize(reader->read(samples.data(), static_cast<size_t>(reader->info().frames)) * channels);
		return samples;
	}

	// Ticks at 120 BPM, the new project's tempo.
	int64_t ticksAt(int64_t samples)
	{
		return gnubase::time::TempoMap(120.0).toTicks(samples, 48000.0);
	}

	Json byId(const Json& list, const Json& id)
	{
		for (const Json& item : list)
			if (item.at("id") == id)
				return item;
		FAIL_CHECK("no " << id);
		return {};
	}

	// An engine with a saved project, so that imports can copy and convert into its media folder.
	struct SavedProject
	{
		test::TempDir dir;
		Engine engine;
		Client client{engine};
		fs::path folder = dir.path() / "project";
		fs::path media = folder / "Audio";
		fs::path library = dir.path() / "library";

		SavedProject()
		{
			fs::create_directories(folder);
			run(client, "project.save", {{"path", utf8(folder / "Song.dawproject")}, {"embedMedia", false}});
		}
	};
}

TEST_CASE("audioFile.import puts files of every supported format on new tracks at the position", "[integration]")
{
	const test::TempDir dir;
	struct Written
	{
		const char* name;
		AudioFormat format;
		SampleFormat sampleFormat;
		int channels;
	};
	std::vector<std::string> files;
	for (const Written& file : {Written{"int16.wav", AudioFormat::Wav, SampleFormat::Int16, 1},
			 Written{"int24.wav", AudioFormat::Wav, SampleFormat::Int24, 2},
			 Written{"float.wav", AudioFormat::Wav, SampleFormat::Float32, 2},
			 Written{"take.aiff", AudioFormat::Aiff, SampleFormat::Int24, 2},
			 Written{"take.flac", AudioFormat::Flac, SampleFormat::Int16, 1}})
	{
		writeFile(dir.path() / file.name, 4800, file.channels, 48000.0, file.format, file.sampleFormat);
		files.push_back(utf8(dir.path() / file.name));
	}
	writeFile(dir.path() / "rf64.wav", 4800, 2, 48000.0, AudioFormat::Wav, SampleFormat::Int24, Rf64::Always);
	files.push_back(utf8(dir.path() / "rf64.wav"));
	writeWave64(dir.path() / "take.w64", 4800);
	REQUIRE(AudioFileReader::open(utf8(dir.path() / "take.w64"))->info().frames == 4800);
	files.push_back(utf8(dir.path() / "take.w64"));
	files.push_back(dataFile("sine440.ogg"));
	files.push_back(dataFile("sine440.mp3"));

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json result = run(client, "audioFile.import", {{"files", files}, {"position", 96000}});
	REQUIRE(result.at("tracks").size() == files.size());
	REQUIRE(result.at("events").size() == files.size());
	REQUIRE(result.at("media").size() == files.size());
	CHECK(result.at("job").is_null());

	const Json project = run(client, "project.get");
	REQUIRE(project.at("tracks").size() == files.size());
	for (size_t i = 0; i < files.size(); ++i)
	{
		INFO(files[i]);
		const Json media = byId(project.at("media"), result.at("media")[i]);
		// Without copy, the file stays where it is; the Ogg Vorbis and MP3 files become WAV files in the folder that
		// unsaved projects record into.
		const fs::path recordings = dir.path() / "settings" / "Recordings";
		if (i == files.size() - 2)
			CHECK(media.at("path") == utf8(recordings / "sine440.wav"));
		else if (i == files.size() - 1)
			CHECK(media.at("path") == utf8(recordings / "sine440-2.wav"));
		else
			CHECK(media.at("path") == files[i]);
		const Json track = byId(project.at("tracks"), result.at("tracks")[i]);
		CHECK(track.at("type") == "audio");
		CHECK(track.at("name") == fs::u8path(files[i]).stem().u8string());
		const Json channel = byId(project.at("channels"), track.at("channel"));
		CHECK(channel.at("format") == (media.at("channels") == 1 ? "mono" : "stereo"));
		const Json event = byId(project.at("audioEvents"), result.at("events")[i]);
		CHECK(event.at("track") == track.at("id"));
		CHECK(event.at("position") == ticksAt(96000)); // new tracks are musical
		CHECK(event.at("offset") == 0);
		CHECK(event.at("length") == media.at("length"));
	}

	// The whole import is one undo step.
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Import audio files");
	run(client, "history.undo");
	const Json undone = run(client, "project.get");
	CHECK(undone.at("tracks").empty());
	CHECK(undone.at("media").empty());
	CHECK(undone.at("audioEvents").empty());
}

TEST_CASE("audioFile.import lays files out one after another on one track", "[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "a.wav", 4800);
	writeFile(dir.path() / "b.wav", 4410, 2, 44100.0); // 4800 frames of the project's 48 kHz
	writeFile(dir.path() / "c.wav", 100);
	const Json files = {utf8(dir.path() / "a.wav"), utf8(dir.path() / "b.wav"), utf8(dir.path() / "c.wav")};

	Engine engine;
	Client client(engine);

	SECTION("on a new track with oneTrack")
	{
		const Json result =
			run(client, "audioFile.import", {{"files", files}, {"position", 48000}, {"oneTrack", true}});
		REQUIRE(result.at("tracks").size() == 1);
		const Json project = run(client, "project.get");
		REQUIRE(project.at("audioEvents").size() == 3);
		const std::vector<int64_t> starts{48000, 52800, 57600};
		for (size_t i = 0; i < 3; ++i)
		{
			const Json event = byId(project.at("audioEvents"), result.at("events")[i]);
			CHECK(event.at("track") == result.at("tracks")[0]);
			CHECK(event.at("position") == ticksAt(starts[i]));
		}
		CHECK(project.at("tracks")[0].at("name") == "a");
	}

	SECTION("on a track that is there with oneTrack, in its time base")
	{
		const Json track =
			run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"name", "Drums"}}).at("track");
		const Json result =
			run(client, "audioFile.import", {{"files", files}, {"track", track.at("id")}, {"oneTrack", true}});
		CHECK(result.at("tracks").empty());
		const Json project = run(client, "project.get");
		REQUIRE(project.at("tracks").size() == 1);
		const std::vector<int64_t> starts{0, 4800, 9600};
		for (size_t i = 0; i < 3; ++i)
		{
			const Json event = byId(project.at("audioEvents"), result.at("events")[i]);
			CHECK(event.at("track") == track.at("id"));
			CHECK(event.at("position") == starts[i]);
		}
	}

	SECTION("the first on a track that is there, the others on new tracks, all at position")
	{
		const Json track =
			run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"name", "Drums"}}).at("track");
		const Json result =
			run(client, "audioFile.import", {{"files", files}, {"track", track.at("id")}, {"position", 48000}});
		REQUIRE(result.at("tracks").size() == 2);
		Json project = run(client, "project.get");
		REQUIRE(project.at("tracks").size() == 3);
		CHECK(project.at("tracks")[1].at("name") == "b");
		CHECK(project.at("tracks")[2].at("name") == "c");
		const Json onTracks = {track.at("id"), result.at("tracks")[0], result.at("tracks")[1]};
		for (size_t i = 0; i < 3; ++i)
		{
			const Json event = byId(project.at("audioEvents"), result.at("events")[i]);
			CHECK(event.at("track") == onTracks[i]);
			CHECK(event.at("position") == (i == 0 ? int64_t{48000} : ticksAt(48000))); // new tracks are musical
		}

		// One undo step takes the events and the new tracks.
		run(client, "history.undo");
		project = run(client, "project.get");
		CHECK(project.at("tracks").size() == 1);
		CHECK(project.at("audioEvents").empty());
	}
}

TEST_CASE("audioFile.import converts files into the media folder at the project's sample rate", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "slow.wav", 4410, 2, 44100.0);
	writeFile(song.library / "fine.wav", 4800, 2, 48000.0);
	const Json files = {utf8(song.library / "slow.wav"), utf8(song.library / "fine.wav"), dataFile("sine440.mp3")};
	const Json result = run(song.client, "audioFile.import", {{"files", files}, {"convert", true}});
	const Json project = run(song.client, "project.get");

	// The 44.1 kHz file and the MP3 become 48 kHz WAV files in the media folder; the 48 kHz WAV file stays.
	const Json slow = byId(project.at("media"), result.at("media")[0]);
	CHECK(slow.at("path") == utf8(song.media / "slow.wav"));
	CHECK(slow.at("sampleRate") == 48000.0);
	CHECK(slow.at("length") == 4800);
	const AudioFileInfo info = AudioFileReader::open(utf8(song.media / "slow.wav"))->info();
	CHECK(info.format == AudioFormat::Wav);
	CHECK(info.sampleRate == 48000.0);
	CHECK(info.channels == 2);
	CHECK(byId(project.at("media"), result.at("media")[1]).at("path") == files[1]);
	const Json mp3 = byId(project.at("media"), result.at("media")[2]);
	CHECK(mp3.at("path") == utf8(song.media / "sine440.wav"));
	CHECK(AudioFileReader::open(utf8(song.media / "sine440.wav"))->info().format == AudioFormat::Wav);
	// The clips keep the names of the files imported.
	CHECK(byId(project.at("clips"), byId(project.at("audioEvents"), result.at("events")[2]).at("clip")).at("name") ==
		"sine440");
}

TEST_CASE("audioFile.import always converts MP3 and Ogg Vorbis files to WAV files in the media folder", "[integration]")
{
	SavedProject song;
	fs::create_directories(song.library);
	fs::copy_file(dataFile("sine440.mp3"), song.library / "song.mp3");
	fs::copy_file(dataFile("sine440.ogg"), song.library / "loop.ogg");
	writeFile(song.library / "take.flac", 4410, 2, 44100.0, AudioFormat::Flac, SampleFormat::Int16);
	const std::vector<std::string> files{
		utf8(song.library / "song.mp3"), utf8(song.library / "loop.ogg"), utf8(song.library / "take.flac")};
	const Json result = run(song.client, "audioFile.import", {{"files", files}});
	const Json project = run(song.client, "project.get");

	// Without convert, the MP3 and the Ogg Vorbis file become 32-bit float WAV files at their own sample rate, with
	// the signal they decode to; the clips and tracks keep the names of the files imported.
	for (size_t i = 0; i < 2; ++i)
	{
		const std::string stem = fs::u8path(files[i]).stem().u8string();
		INFO(stem);
		const std::string wav = utf8(song.media / (stem + ".wav"));
		const Json media = byId(project.at("media"), result.at("media")[i]);
		CHECK(media.at("path") == wav);
		CHECK(media.at("sampleRate") == 44100.0);
		const AudioFileInfo info = AudioFileReader::open(wav)->info();
		CHECK(info.format == AudioFormat::Wav);
		CHECK(info.sampleFormat == SampleFormat::Float32);
		CHECK(info.sampleRate == 44100.0);
		CHECK(readAll(wav) == readAll(files[i]));
		const Json event = byId(project.at("audioEvents"), result.at("events")[i]);
		CHECK(byId(project.at("clips"), event.at("clip")).at("name") == stem);
		CHECK(byId(project.at("tracks"), result.at("tracks")[i]).at("name") == stem);
	}
	// FLAC stays as it is.
	CHECK(byId(project.at("media"), result.at("media")[2]).at("path") == files[2]);
	CHECK(!fs::exists(song.media / "take.wav"));

	// With copy, a converted file isn't copied as well; with convert, it also goes to the project's sample rate.
	const Json copied = run(song.client, "audioFile.import", {{"files", {files[0]}}, {"copy", true}});
	CHECK(copied.at("job").is_null());
	CHECK(byId(run(song.client, "project.get").at("media"), copied.at("media")[0]).at("path") ==
		utf8(song.media / "song-2.wav"));
	const Json converted = run(song.client, "audioFile.import", {{"files", {files[1]}}, {"convert", true}});
	CHECK(byId(run(song.client, "project.get").at("media"), converted.at("media")[0]).at("sampleRate") == 48000.0);

	// So does the pool's Import Medium.
	const Json pooled = run(song.client, "audioFile.import", {{"files", {files[0]}}, {"clipsOnly", true}});
	CHECK(byId(run(song.client, "project.get").at("media"), pooled.at("media")[0]).at("path") ==
		utf8(song.media / "song-3.wav"));
}

TEST_CASE("audioFile.import converts MP3 and Ogg Vorbis files of an unsaved project into its recordings folder",
	"[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "take.flac", 4410, 2, 44100.0, AudioFormat::Flac, SampleFormat::Int16);
	const std::vector<std::string> files{
		dataFile("sine440.mp3"), dataFile("sine440.ogg"), utf8(dir.path() / "take.flac")};
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const fs::path recordings = dir.path() / "settings" / "Recordings";

	// A file that fails after an MP3 file was converted: nothing is imported and the converted file is removed.
	const Json empty = run(client, "project.get");
	CHECK_THAT(reject(client, "audioFile.import", {{"files", {files[0], utf8(dir.path() / "gone.wav")}}}),
		ContainsSubstring("gone.wav"));
	CHECK(run(client, "project.get") == empty);
	CHECK(!fs::exists(recordings / "sine440.wav"));

	// Like the recordings of an unsaved project, they go into Recordings in the settings folder.
	const Json result = run(client, "audioFile.import", {{"files", files}, {"oneTrack", true}});
	const Json project = run(client, "project.get");
	const std::vector<std::string> names{"sine440.wav", "sine440-2.wav"};
	for (size_t i = 0; i < names.size(); ++i)
	{
		INFO(names[i]);
		CHECK(byId(project.at("media"), result.at("media")[i]).at("path") == utf8(recordings / names[i]));
		const AudioFileInfo info = AudioFileReader::open(utf8(recordings / names[i]))->info();
		CHECK(info.format == AudioFormat::Wav);
		CHECK(info.sampleRate == 44100.0);
	}
	CHECK(byId(project.at("media"), result.at("media")[2]).at("path") == files[2]);

	const fs::path folder = dir.path() / "project";
	fs::create_directories(folder);
	// The first save copies them into the project's media folder with a job and points the media at the copies as
	// an undo step of its own (reference manual p. 360); the file from outside stays where it is.
	const Json saved = run(client, "project.save", {{"path", utf8(folder / "Song.dawproject")}, {"embedMedia", false}});
	REQUIRE(saved.at("job").is_object());
	CHECK(saved.at("job").at("kind") == "project.save");
	const Json job = waitForJob(client, saved.at("job").at("id").get<uint64_t>());
	REQUIRE(job.at("state") == "done");
	CHECK(job.at("result").at("copied").size() == 2);
	const Json moved = run(client, "project.get");
	for (size_t i = 0; i < names.size(); ++i)
	{
		INFO(names[i]);
		CHECK(byId(moved.at("media"), result.at("media")[i]).at("path") == utf8(folder / "Audio" / names[i]));
	}
	CHECK(byId(moved.at("media"), result.at("media")[2]).at("path") == files[2]);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Copy recordings into the project");
	run(client, "history.undo");
	CHECK(
		byId(run(client, "project.get").at("media"), result.at("media")[0]).at("path") == utf8(recordings / names[0]));
	run(client, "history.redo");

	// Saving again, also as another file, copies nothing: the files are the project's now.
	CHECK(run(client, "project.save").at("job").is_null());
	CHECK(run(client, "project.save", {{"path", utf8(folder / "Copy.dawproject")}}).at("job").is_null());
}

TEST_CASE("audioFile.import refuses MP3 files of an unsaved project without a folder to convert them into (#611)",
	"[integration]")
{
	const test::TempDir dir;
	const fs::path file = dir.path() / "not a folder";
	REQUIRE(std::ofstream(file) << "a file");
	const test::TempFolderAt temporary(file); // and there is no settings folder
	Engine engine;
	Client client(engine);
	const Json before = run(client, "project.get");
	CHECK_THAT(
		reject(client, "audioFile.import", {{"files", {dataFile("sine440.mp3")}}}), ContainsSubstring("no folder"));
	CHECK(run(client, "project.get") == before);
}

TEST_CASE("audioFile.import splits channels into mono files on tracks of their own", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "room.wav", 1000, 2);
	writeFile(song.library / "voice.wav", 1000, 1);
	writeFile(song.library / "surround.wav", 1000, 6);
	const Json files = {
		utf8(song.library / "room.wav"), utf8(song.library / "voice.wav"), utf8(song.library / "surround.wav")};
	const Json result = run(song.client, "audioFile.import", {{"files", files}, {"splitChannels", true}});
	REQUIRE(result.at("tracks").size() == 9);
	const Json project = run(song.client, "project.get");

	const std::vector<std::string> names{"room-L", "room-R", "voice", "surround-L", "surround-R", "surround-C",
		"surround-LFE", "surround-Ls", "surround-Rs"};
	for (size_t i = 0; i < names.size(); ++i)
	{
		INFO(names[i]);
		const Json track = byId(project.at("tracks"), result.at("tracks")[i]);
		CHECK(track.at("name") == names[i]);
		CHECK(byId(project.at("channels"), track.at("channel")).at("format") == "mono");
		const Json media = byId(project.at("media"), result.at("media")[i]);
		CHECK(media.at("channels") == 1);
		CHECK(media.at("length") == 1000);
		if (names[i] != "voice") // a mono file stays as it is
			CHECK(media.at("path") == utf8(song.media / (names[i] + ".wav")));
		const Json event = byId(project.at("audioEvents"), result.at("events")[i]);
		CHECK(event.at("track") == track.at("id"));
		CHECK(event.at("position") == 0);
	}

	// Each file has one channel of the original.
	const std::vector<float> stereo = rampSamples(2, 1000);
	const std::vector<float> right = readAll(utf8(song.media / "room-R.wav"));
	REQUIRE(right.size() == 1000);
	for (size_t frame = 0; frame < 1000; ++frame)
		CHECK(right[frame] == stereo[(frame * 2) + 1]);

	// track places the first file that isn't split; the channels of the others go on new tracks, all at position.
	writeFile(song.library / "kit.wav", 1000, 2);
	writeFile(song.library / "clap.wav", 1000, 1);
	const Json drums = run(song.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json placed = run(song.client, "audioFile.import",
		{{"files", {utf8(song.library / "kit.wav"), utf8(song.library / "clap.wav")}}, {"splitChannels", true},
			{"track", drums.at("id")}, {"position", 4800}});
	REQUIRE(placed.at("tracks").size() == 2);
	const Json after = run(song.client, "project.get");
	for (size_t i = 0; i < 2; ++i)
	{
		const Json channel = byId(after.at("audioEvents"), placed.at("events")[i]);
		CHECK(channel.at("track") == placed.at("tracks")[i]);
		CHECK(channel.at("position") == ticksAt(4800)); // new tracks are musical
	}
	const Json clap = byId(after.at("audioEvents"), placed.at("events")[2]);
	CHECK(clap.at("track") == drums.at("id"));
	CHECK(clap.at("position") == 4800);
}

TEST_CASE("audioFile.import combines oneTrack with splitChannels for mixed mono and stereo files", "[integration]")
{
	const bool existingTrack = GENERATE(false, true);
	INFO("existing track: " << existingTrack);
	SavedProject song;
	writeFile(song.library / "first.wav", 4800, 1);
	writeFile(song.library / "stereo.wav", 9600, 2);
	writeFile(song.library / "last.wav", 2400, 1);
	const Json files = {
		utf8(song.library / "first.wav"), utf8(song.library / "stereo.wav"), utf8(song.library / "last.wav")};
	Json parameters = {{"files", files}, {"position", 48000}, {"oneTrack", true}, {"splitChannels", true}};
	Json monoTrack;
	if (existingTrack)
	{
		const Json track = run(
			song.client, "track.add", {{"type", "audio"}, {"channels", 1}, {"timeBase", "linear"}, {"name", "Mono"}})
							   .at("track");
		monoTrack = track.at("id");
		parameters["track"] = monoTrack;
	}
	const Json result = run(song.client, "audioFile.import", parameters);
	REQUIRE(result.at("tracks").size() == (existingTrack ? 2 : 3));
	REQUIRE(result.at("events").size() == 4);
	REQUIRE(result.at("media").size() == 4);
	if (!existingTrack)
		monoTrack = result.at("tracks")[0];
	const size_t split = existingTrack ? 0 : 1;
	const Json tracks = {monoTrack, result.at("tracks")[split], result.at("tracks")[split + 1], monoTrack};
	// Only the first mono file advances the sequence; both split channels start at the import position.
	const std::vector<int64_t> starts{
		existingTrack ? 48000 : ticksAt(48000), ticksAt(48000), ticksAt(48000), existingTrack ? 52800 : ticksAt(52800)};
	const std::vector<int64_t> lengths{4800, 9600, 9600, 2400};
	const Json project = run(song.client, "project.get");
	REQUIRE(project.at("tracks").size() == 3);
	REQUIRE(project.at("audioEvents").size() == 4);
	for (size_t i = 0; i < 4; ++i)
	{
		INFO("event: " << i);
		const Json event = byId(project.at("audioEvents"), result.at("events")[i]);
		CHECK(event.at("track") == tracks[i]);
		CHECK(event.at("position") == starts[i]);
		const Json track = byId(project.at("tracks"), tracks[i]);
		CHECK(byId(project.at("channels"), track.at("channel")).at("format") == "mono");
		const Json media = byId(project.at("media"), result.at("media")[i]);
		CHECK(media.at("channels") == 1);
		CHECK(media.at("length") == lengths[i]);
	}
}

TEST_CASE("audioFile.import names split files as nameFormat says", "[integration]")
{
	struct Format
	{
		const char* format;
		const char* separator;
	};
	const Format format =
		GENERATE(Format{"dash", "-"}, Format{"underscore", "_"}, Format{"dot", "."}, Format{"space", " "});
	INFO(format.format);
	SavedProject song;
	// No hitpoint jobs: one that ends between the last two project.get calls changes the project they compare.
	run(song.client, "settings.set", {{"key", "editing.automaticHitpointDetection"}, {"value", false}});
	writeFile(song.library / "room.wav", 1000, 2);
	writeFile(song.library / "big.wav", 100, 10); // beyond 8 channels: numbered
	const Json result = run(song.client, "audioFile.import",
		{{"files", {utf8(song.library / "room.wav"), utf8(song.library / "big.wav")}}, {"splitChannels", true},
			{"nameFormat", format.format}});
	REQUIRE(result.at("media").size() == 12);
	const Json project = run(song.client, "project.get");
	const std::string separator = format.separator;
	const std::vector<std::string> names{
		"room" + separator + "L", "room" + separator + "R", "big" + separator + "1", "big" + separator + "10"};
	const std::vector<size_t> indices{0, 1, 2, 11};
	for (size_t i = 0; i < names.size(); ++i)
	{
		INFO(names[i]);
		const Json media = byId(project.at("media"), result.at("media")[indices[i]]);
		CHECK(media.at("path") == utf8(song.media / (names[i] + ".wav")));
		CHECK(byId(project.at("tracks"), result.at("tracks")[indices[i]]).at("name") == names[i]);
	}

	// The default is dash; an unknown format is rejected.
	writeFile(song.library / "hall.wav", 1000, 2);
	const Json plain = run(song.client, "audioFile.import",
		{{"files", {utf8(song.library / "hall.wav")}}, {"splitChannels", true}, {"clipsOnly", true}});
	CHECK(byId(run(song.client, "project.get").at("media"), plain.at("media")[0]).at("path") ==
		utf8(song.media / "hall-L.wav"));
	const Json before = run(song.client, "project.get");
	reject(song.client, "audioFile.import",
		{{"files", {utf8(song.library / "room.wav")}}, {"splitChannels", true}, {"nameFormat", "slash"}});
	CHECK(run(song.client, "project.get") == before);
}

TEST_CASE("audioFile.import splits and converts a file in one pass into mono files at the project's sample rate",
	"[integration]")
{
	// One second at 44.1 kHz, which the conversion reads in several pieces, the last one shorter; and a length that
	// has no whole number of frames at 48 kHz (20001 * 48000 / 44100 = 21769.8), so the converted length is rounded.
	const int64_t frames = GENERATE(int64_t{44100}, int64_t{20001});
	const int64_t converted = std::llround(static_cast<double>(frames) * 48000.0 / 44100.0);
	INFO(frames << " frames");
	SavedProject song;
	REQUIRE(run(song.client, "project.get").at("sampleRate") == 48000.0);
	writeFile(song.library / "room.wav", frames, 2, 44100.0);
	const Json result = run(song.client, "audioFile.import",
		{{"files", {utf8(song.library / "room.wav")}}, {"splitChannels", true}, {"convert", true}});
	REQUIRE(result.at("tracks").size() == 2);
	REQUIRE(result.at("media").size() == 2);
	const Json project = run(song.client, "project.get");

	// What each channel of the original sounds like at 48 kHz, converted on its own.
	const std::vector<float> stereo = rampSamples(2, frames);
	const std::vector<std::string> names{"room-L", "room-R"};
	for (size_t channel = 0; channel < names.size(); ++channel)
	{
		INFO(names[channel]);
		const Json track = byId(project.at("tracks"), result.at("tracks")[channel]);
		CHECK(track.at("name") == names[channel]);
		CHECK(byId(project.at("channels"), track.at("channel")).at("format") == "mono");
		const Json media = byId(project.at("media"), result.at("media")[channel]);
		const std::string path = utf8(song.media / (names[channel] + ".wav"));
		CHECK(media.at("path") == path);
		CHECK(media.at("channels") == 1);
		CHECK(media.at("sampleRate") == 48000.0);
		CHECK(media.at("length") == converted);
		const AudioFileInfo info = AudioFileReader::open(path)->info();
		CHECK(info.format == AudioFormat::Wav);
		CHECK(info.sampleRate == 48000.0);
		CHECK(info.channels == 1);
		CHECK(info.frames == converted);
		const Json event = byId(project.at("audioEvents"), result.at("events")[channel]);
		CHECK(event.at("track") == track.at("id"));
		CHECK(event.at("position") == 0);

		std::vector<float> original(static_cast<size_t>(frames));
		for (size_t frame = 0; frame < original.size(); ++frame)
			original[frame] = stereo[(frame * 2) + channel];
		Resampler resampler(44100.0, 48000.0, 1, original.size());
		std::vector<float> expected;
		resampler.process(original.data(), original.size(), expected);
		resampler.finish(expected);
		REQUIRE(expected.size() == static_cast<size_t>(converted));

		// The file holds its own channel, not the other one: the channels are 0.1 apart.
		const std::vector<float> samples = readAll(path);
		REQUIRE(samples.size() == expected.size());
		float largest = 0.0f;
		size_t worst = 0;
		for (size_t frame = 0; frame < samples.size(); ++frame)
			if (const float difference = std::abs(samples[frame] - expected[frame]); difference > largest)
			{
				largest = difference;
				worst = frame;
			}
		INFO("frame " << worst << " differs by " << largest);
		CHECK(largest < 1e-5f);
	}

	// In one pass: the media folder holds the two mono files and no other audio file, such as a converted stereo file
	// (#685); only their peak files may be next to them. The peaks are written after the import, so the folder is
	// listed once both are ready, not while a peak file is still a temporary one (#2059).
	test::settlePeaks(song.client);
	std::set<std::string> written;
	for (const fs::directory_entry& entry : fs::directory_iterator(song.media))
		if (entry.path().extension() != ".gbpeaks")
			written.insert(utf8(entry.path().filename()));
	CHECK(written == std::set<std::string>{"room-L.wav", "room-R.wav"});
}

TEST_CASE("audioFile.import copies files into the media folder with one job", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "a.wav", 480);
	writeFile(song.library / "b.wav", 480);
	writeFile(song.media / "inside.wav", 480); // already in the project folder
	const Json files = {utf8(song.library / "a.wav"), utf8(song.library / "b.wav"), utf8(song.media / "inside.wav")};
	const Json result = run(song.client, "audioFile.import", {{"files", files}, {"copy", true}});
	REQUIRE(result.at("job").is_object());
	CHECK(result.at("job").at("kind") == "audioFile.import");
	const Json job = waitForJob(song.client, result.at("job").at("id").get<uint64_t>());
	REQUIRE(job.at("state") == "done");
	CHECK(job.at("result").at("copied").size() == 2);

	const Json project = run(song.client, "project.get");
	CHECK(byId(project.at("media"), result.at("media")[0]).at("path") == utf8(song.media / "a.wav"));
	CHECK(byId(project.at("media"), result.at("media")[1]).at("path") == utf8(song.media / "b.wav"));
	CHECK(byId(project.at("media"), result.at("media")[2]).at("path") == utf8(song.media / "inside.wav"));
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Copy imported files into the project");
}

TEST_CASE("audioFile.import rejects what it can't do and then changes nothing", "[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "slow.wav", 441, 2, 44100.0);
	const std::string slow = utf8(dir.path() / "slow.wav");
	Engine engine;
	Client client(engine);

	CHECK_THAT(reject(client, "audioFile.import", {{"files", Json::array()}}), ContainsSubstring("files"));
	CHECK_THAT(reject(client, "audioFile.import", {{"files", {utf8(dir.path() / "gone.wav")}}}),
		ContainsSubstring("gone.wav"));
	for (const char* option : {"copy", "convert", "splitChannels"})
	{
		INFO(option);
		CHECK_THAT(reject(client, "audioFile.import", {{"files", {slow}}, {option, true}}), ContainsSubstring("save"));
	}
	const Json midi = run(client, "track.add", {{"type", "midi"}}).at("track");
	CHECK_THAT(reject(client, "audioFile.import", {{"files", {slow}}, {"track", midi.at("id")}}),
		ContainsSubstring("audio track"));
	CHECK_THAT(
		reject(client, "audioFile.import", {{"files", {slow}}, {"position", -1}}), ContainsSubstring("position"));

	// A file that fails after others were converted: nothing is imported and the converted files are removed.
	const fs::path folder = dir.path() / "project";
	fs::create_directories(folder);
	run(client, "project.save", {{"path", utf8(folder / "Song.dawproject")}, {"embedMedia", false}});
	const Json before = run(client, "project.get");
	CHECK_THAT(
		reject(client, "audioFile.import", {{"files", {slow, utf8(dir.path() / "gone.wav")}}, {"convert", true}}),
		ContainsSubstring("gone.wav"));
	CHECK(run(client, "project.get") == before);
	CHECK(!fs::exists(folder / "Audio" / "slow.wav"));
}

namespace
{
	// A small OMF 2.0 file for the OMF import (#202): objects with named properties in a Bento container, values in
	// the order of the file's bytes and references through each object's list of keys, as the OMF reader expects.
	class OmfWriter
	{
	public:
		OmfWriter(bool bigEndian, bool referenceLists) : m_bigEndian(bigEndian), m_referenceLists(referenceLists) {}

		uint32_t add(const char* type)
		{
			const auto id = static_cast<uint32_t>(g_firstObject + m_objects.size());
			m_objects.emplace_back();
			set(id, "OMFI:OOBJ:ObjClass", "omfi:ClassID", std::vector<uint8_t>(type, type + 4));
			return id;
		}

		void set(uint32_t object, std::string name, std::string type, std::vector<uint8_t> bytes)
		{
			m_objects.at(object - g_firstObject).push_back({std::move(name), std::move(type), std::move(bytes)});
		}

		std::vector<uint8_t> number(uint64_t value, size_t size) const
		{
			std::vector<uint8_t> bytes(size);
			for (size_t i = 0; i < size; ++i)
				bytes[m_bigEndian ? size - 1 - i : i] = static_cast<uint8_t>(value >> (8 * i));
			return bytes;
		}

		void integer(uint32_t object, std::string name, int64_t value)
		{
			set(object, std::move(name), "omfi:Int32", number(static_cast<uint64_t>(value), 4));
		}

		void text(uint32_t object, std::string name, const std::string& value)
		{
			std::vector<uint8_t> bytes(value.begin(), value.end());
			bytes.push_back(0);
			set(object, std::move(name), "omfi:String", std::move(bytes));
		}

		void rate(uint32_t object, std::string name, uint32_t numerator)
		{
			std::vector<uint8_t> bytes = number(numerator, 4);
			const std::vector<uint8_t> denominator = number(1, 4);
			bytes.insert(bytes.end(), denominator.begin(), denominator.end());
			set(object, std::move(name), "omfi:Rational", std::move(bytes));
		}

		void uid(uint32_t object, std::string name, uint32_t mob)
		{
			std::vector<uint8_t> bytes = number(7, 4); // prefix, major, minor
			for (const uint32_t part : {mob, 0U})
			{
				const std::vector<uint8_t> more = number(part, 4);
				bytes.insert(bytes.end(), more.begin(), more.end());
			}
			set(object, std::move(name), "omfi:UID", std::move(bytes));
		}

		void reference(uint32_t object, std::string name, uint32_t target)
		{
			set(object, std::move(name), "omfi:ObjRef", number(key(object, target), 4));
		}

		void references(uint32_t object, std::string name, const std::vector<uint32_t>& targets)
		{
			std::vector<uint8_t> bytes = number(targets.size(), 2);
			for (const uint32_t target : targets)
			{
				const std::vector<uint8_t> more = number(key(object, target), 4);
				bytes.insert(bytes.end(), more.begin(), more.end());
			}
			set(object, std::move(name), "omfi:ObjRefArray", std::move(bytes));
		}

		void save(const fs::path& path) const
		{
			std::vector<uint8_t> data;
			std::vector<uint8_t> toc;
			std::map<std::string, uint32_t> names;
			std::vector<std::pair<uint32_t, std::string>> naming; // (property or type id, name) in order
			const auto append = [](std::vector<uint8_t>& to, const std::vector<uint8_t>& bytes)
			{ to.insert(to.end(), bytes.begin(), bytes.end()); };
			const auto nameId = [&](const std::string& name, uint32_t kind)
			{
				const auto [found, added] = names.emplace(name, g_firstName + static_cast<uint32_t>(names.size()));
				if (added)
					naming.emplace_back(kind, name);
				return found->second;
			};
			// The table of contents is written in blocks: an entry that doesn't fit into what is left of a block goes
			// into the next one, and zeros pad the rest of the block.
			const auto put = [&](const std::vector<uint8_t>& bytes)
			{
				if ((toc.size() % g_blockSize) + bytes.size() > g_blockSize)
					toc.resize(((toc.size() / g_blockSize) + 1) * g_blockSize);
				append(toc, bytes);
			};
			const auto entry = [&](uint8_t code, const std::vector<uint32_t>& operands)
			{
				std::vector<uint8_t> bytes{code};
				for (const uint32_t operand : operands)
					append(bytes, number(operand, 4));
				put(bytes);
			};
			const auto value = [&](const std::vector<uint8_t>& bytes)
			{
				if (bytes.size() <= 4)
				{
					std::vector<uint8_t> immediate{static_cast<uint8_t>(9 + bytes.size())};
					if (!bytes.empty())
					{
						append(immediate, bytes);
						immediate.resize(5); // padded to 4 bytes
					}
					put(immediate);
					return;
				}
				entry(5, {static_cast<uint32_t>(data.size()), static_cast<uint32_t>(bytes.size())});
				append(data, bytes);
			};
			for (size_t i = 0; i < m_objects.size(); ++i)
			{
				const auto object = static_cast<uint32_t>(g_firstObject + i);
				for (size_t p = 0; p < m_objects[i].size(); ++p)
				{
					const Property& property = m_objects[i][p];
					const uint32_t name = nameId(property.name, g_propertyName);
					const uint32_t type = nameId(property.type, g_typeName);
					if (p == 0)
						entry(1, {object, name, type});
					else
						entry(2, {name, type});
					value(property.bytes);
					if (p == 0 && m_referenceLists && m_keys.count(object) != 0)
						entry(15, {object + g_listOffset});
				}
				if (m_keys.count(object) == 0)
					continue;
				std::vector<uint8_t> pairs;
				for (const auto& [target, key] : m_keys.at(object))
				{
					append(pairs, number(key, 4));
					append(pairs, number(target, 4));
				}
				if (m_referenceLists)
					entry(1, {object + g_listOffset, g_references, g_referenceData});
				else
					entry(2, {g_references, g_referenceData});
				value(pairs);
			}
			for (const auto& [kind, name] : naming)
			{
				std::vector<uint8_t> bytes(name.begin(), name.end());
				bytes.push_back(0);
				entry(1, {names.at(name), kind, g_string});
				value(bytes);
			}
			std::vector<uint8_t> file = data;
			append(file, toc);
			append(file, {0xA4, 'C', 'M', 0xA5, 'H', 'd', 'r', 0xD7});
			append(file, number(0, 2));                  // flags
			append(file, number(g_blockSize / 1024, 2)); // block size in KiB
			append(file, number(2, 2));                  // OMF 2.0
			append(file, number(0, 2));
			append(file, number(data.size(), 4));
			append(file, number(toc.size(), 4));
			std::ofstream(path, std::ios::binary)
				.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
		}

	private:
		static constexpr size_t g_blockSize = 1024; // smaller than the table of contents, which takes several blocks
		static constexpr uint32_t g_firstObject = 1000;
		static constexpr uint32_t g_firstName = 64;
		static constexpr uint32_t g_listOffset = 5000;
		static constexpr uint32_t g_string = 21;
		static constexpr uint32_t g_typeName = 23;
		static constexpr uint32_t g_propertyName = 24;
		static constexpr uint32_t g_references = 31;
		static constexpr uint32_t g_referenceData = 32;

		struct Property
		{
			std::string name;
			std::string type;
			std::vector<uint8_t> bytes;
		};

		// References are keys of their object, here other numbers than the objects'.
		uint32_t key(uint32_t object, uint32_t target)
		{
			std::map<uint32_t, uint32_t>& keys = m_keys[object];
			return keys.emplace(target, static_cast<uint32_t>(0x70000 + keys.size())).first->second;
		}

		bool m_bigEndian;
		bool m_referenceLists;
		std::vector<std::vector<Property>> m_objects;
		std::map<uint32_t, std::map<uint32_t, uint32_t>> m_keys; // by object: target to key
	};

	std::vector<uint8_t> fileBytes(const fs::path& path)
	{
		std::ifstream in(path, std::ios::binary);
		return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
	}

	// A composition of three tracks: "Dialog" at 25 frames per second with a filler, an effect on a clip of the
	// embedded kick through its master mob, a transition and a nested scope with a clip of the snare file next to the
	// OMF file; a video track; and a track without a name at 48 kHz with a clip longer than the kick.
	void writeOmf(const fs::path& path, const std::vector<uint8_t>& kick, bool bigEndian, bool referenceLists)
	{
		OmfWriter omf(bigEndian, referenceLists);
		const auto kind = [&omf](const char* id)
		{
			const uint32_t definition = omf.add("DDEF");
			omf.text(definition, "OMFI:DDEF:DataKindID", id);
			return definition;
		};
		const uint32_t sound = kind("omfi:data:Sound");
		const uint32_t picture = kind("omfi:data:Picture");
		const auto component = [&](const char* type, uint32_t dataKind, int64_t length)
		{
			const uint32_t object = omf.add(type);
			omf.reference(object, "OMFI:CPNT:DataKind", dataKind);
			omf.integer(object, "OMFI:CPNT:Length", length);
			return object;
		};
		const auto clip = [&](uint32_t mob, int64_t start, int64_t length)
		{
			const uint32_t object = component("SCLP", sound, length);
			omf.uid(object, "OMFI:SCLP:SourceID", mob);
			omf.integer(object, "OMFI:SCLP:SourceTrackID", 1);
			omf.integer(object, "OMFI:SCLP:StartTime", start);
			return object;
		};
		const auto slot = [&](uint32_t rate, int64_t track, const char* name, uint32_t segment)
		{
			const uint32_t object = omf.add("MSLT");
			const uint32_t description = omf.add("TRKD");
			omf.integer(description, "OMFI:TRKD:TrackID", track);
			if (name != nullptr)
				omf.text(description, "OMFI:TRKD:TrackName", name);
			omf.rate(object, "OMFI:MSLT:EditRate", rate);
			omf.reference(object, "OMFI:MSLT:TrackDesc", description);
			omf.reference(object, "OMFI:MSLT:Segment", segment);
			return object;
		};
		const auto mob = [&](const char* type, uint32_t id, const char* name, const std::vector<uint32_t>& slots)
		{
			const uint32_t object = omf.add(type);
			omf.uid(object, "OMFI:MOBJ:MobID", id);
			omf.text(object, "OMFI:MOBJ:Name", name);
			omf.references(object, "OMFI:MOBJ:Slots", slots);
			return object;
		};
		const auto fileMob = [&](uint32_t id, const char* name, uint32_t rate, int64_t length)
		{
			const uint32_t object = mob("SMOB", id, name, {slot(rate, 1, nullptr, component("FILL", sound, length))});
			const uint32_t description = omf.add("WAVD");
			omf.rate(description, "OMFI:MDFL:SampleRate", rate);
			omf.reference(object, "OMFI:SMOB:MediaDescription", description);
			return description;
		};

		fileMob(1, "kick", 48000, 48000);
		const uint32_t data = omf.add("WAVE");
		omf.uid(data, "OMFI:MDAT:MobID", 1);
		omf.set(data, "OMFI:WAVE:Data", "omfi:DataValue", kick);
		const uint32_t snare = fileMob(2, "snare", 44100, 44100);
		const uint32_t locator = omf.add("DOSL");
		omf.text(locator, "OMFI:DOSL:PathName", R"(D:\Mixes\Audio Files\snare.wav)");
		omf.references(snare, "OMFI:MDES:Locator", {locator});
		mob("MMOB", 3, "kick", {slot(48000, 1, nullptr, clip(1, 4800, 43200))});

		// The kick clip is an effect's input (argument -1; the effect's other argument doesn't play), the snare clip
		// the last segment of a nested scope (the scope plays only that one).
		const auto effectSlot = [&](int64_t argument, uint32_t argumentValue)
		{
			const uint32_t object = omf.add("ESLT");
			omf.integer(object, "OMFI:ESLT:ArgID", argument);
			omf.reference(object, "OMFI:ESLT:ArgValue", argumentValue);
			return object;
		};
		const uint32_t effect = component("EFFE", sound, 10);
		omf.references(
			effect, "OMFI:EFFE:EffectSlots", {effectSlot(-1, clip(3, 4800, 10)), effectSlot(1, clip(2, 0, 10))});
		const uint32_t nested = component("NEST", sound, 25);
		omf.references(nested, "OMFI:NEST:Slots", {clip(3, 0, 25), clip(2, 0, 25)});
		const uint32_t dialog = component("SEQU", sound, 50);
		omf.references(dialog, "OMFI:SEQU:Components",
			{component("FILL", sound, 25), effect, component("TRAN", sound, 5), nested});
		const uint32_t unnamed = component("SEQU", sound, 96000);
		omf.references(unnamed, "OMFI:SEQU:Components", {clip(1, 0, 96000)});
		mob("CMOB", 4, "Mix",
			{slot(25, 1, "Dialog", dialog), slot(25, 2, "V1", component("FILL", picture, 100)),
				slot(48000, 3, nullptr, unnamed)});
		omf.save(path);
	}
}

TEST_CASE("omfFile.import puts the clips of an OMF file's audio tracks on new tracks", "[integration]")
{
	const bool bigEndian = GENERATE(false, true);
	const bool referenceLists = GENERATE(false, true);
	INFO("big-endian " << bigEndian << ", reference lists " << referenceLists);
	const test::TempDir dir;
	writeFile(dir.path() / "source" / "kick.wav", 48000, 1);
	writeFile(dir.path() / "mix" / "snare.wav", 44100, 2, 44100.0);
	const std::vector<uint8_t> kick = fileBytes(dir.path() / "source" / "kick.wav");
	const std::string file = utf8(dir.path() / "mix" / "mix.omf");
	writeOmf(dir.path() / "mix" / "mix.omf", kick, bigEndian, referenceLists);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	CHECK(run(client, "omfFile.tracks", {{"file", file}}).at("tracks") ==
		Json::parse(R"([{"name": "Dialog", "type": "audio", "clips": 2}, {"name": "V1", "type": "video", "clips": 0},
			{"name": "", "type": "audio", "clips": 1}])"));

	const Json result = run(client, "omfFile.import", {{"file", file}, {"position", 48000}});
	REQUIRE(result.at("tracks").size() == 2);
	REQUIRE(result.at("media").size() == 2);
	REQUIRE(result.at("events").size() == 3);
	const Json project = run(client, "project.get");
	// The embedded kick is written where an unsaved project's recordings go; the snare is found next to the OMF file.
	const fs::path written = dir.path() / "settings" / "Recordings" / "kick.wav";
	CHECK(byId(project.at("media"), result.at("media")[0]).at("path") == utf8(written));
	CHECK(fileBytes(written) == kick);
	CHECK(byId(project.at("media"), result.at("media")[1]).at("path") == utf8(dir.path() / "mix" / "snare.wav"));

	const Json dialog = byId(project.at("tracks"), result.at("tracks")[0]);
	CHECK(dialog.at("name") == "Dialog");
	CHECK(dialog.at("timeBase") == "linear");
	CHECK(byId(project.at("channels"), dialog.at("channel")).at("format") == "mono");
	CHECK(byId(project.at("tracks"), result.at("tracks")[1]).at("timeBase") == "linear");
	struct Expected
	{
		size_t track;
		int64_t position;
		int64_t offset;
		int64_t length;
	};
	// After a second of filler, 0.4 s of the kick from 0.2 s into the file: 0.1 s into the master clip, which starts
	// 0.1 s into the file. The transition moves the snare back by 0.2 s. The last clip is cut at the kick's end.
	const std::vector<Expected> expected{
		{0, 48000 + 48000, 9600, 19200}, {0, 48000 + 57600, 0, 44100}, {1, 48000, 0, 48000}};
	for (size_t i = 0; i < expected.size(); ++i)
	{
		INFO("event " << i);
		const Json event = byId(project.at("audioEvents"), result.at("events")[i]);
		CHECK(event.at("track") == result.at("tracks")[expected[i].track]);
		CHECK(event.at("position") == expected[i].position);
		CHECK(event.at("offset") == expected[i].offset);
		CHECK(event.at("length") == expected[i].length);
	}

	CHECK(run(client, "history.get").at("steps").back().at("action") == "Import OMF file");
	run(client, "history.undo");
	const Json undone = run(client, "project.get");
	CHECK(undone.at("tracks").empty());
	CHECK(undone.at("audioEvents").empty());

	// tracks chooses audio tracks by their index.
	const Json chosen = run(client, "omfFile.import", {{"file", file}, {"tracks", {2}}});
	CHECK(chosen.at("tracks").size() == 1);
	CHECK(chosen.at("events").size() == 1);
}

TEST_CASE("omfFile.import refuses what it can't import", "[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "kick.wav", 4800, 1);
	const std::vector<uint8_t> kick = fileBytes(dir.path() / "kick.wav");
	writeOmf(dir.path() / "mix.omf", kick, false, false);
	const std::string file = utf8(dir.path() / "mix.omf");
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json empty = run(client, "project.get");

	CHECK_THAT(reject(client, "omfFile.import", {{"file", utf8(dir.path() / "kick.wav")}}),
		ContainsSubstring("isn't an OMF file"));
	CHECK_THAT(reject(client, "omfFile.tracks", {{"file", utf8(dir.path() / "gone.omf")}}), ContainsSubstring("gone"));
	CHECK_THAT(reject(client, "omfFile.import", {{"file", file}, {"tracks", {1}}}), ContainsSubstring("video"));
	CHECK_THAT(reject(client, "omfFile.import", {{"file", file}, {"tracks", {3}}}), ContainsSubstring("no track 3"));
	// The snare isn't where the OMF file says nor next to it. The kick, written before, is removed again.
	CHECK_THAT(reject(client, "omfFile.import", {{"file", file}, {"tracks", {0}}}), ContainsSubstring("snare"));
	CHECK(run(client, "project.get") == empty);
	REQUIRE(fs::exists(dir.path() / "settings" / "Recordings"));
	CHECK(fs::is_empty(dir.path() / "settings" / "Recordings"));

	// OMF 1.0 files have another layout.
	std::vector<uint8_t> old = fileBytes(dir.path() / "mix.omf");
	old[old.size() - 12] = 1;
	std::ofstream(dir.path() / "old.omf", std::ios::binary)
		.write(reinterpret_cast<const char*>(old.data()), static_cast<std::streamsize>(old.size()));
	CHECK_THAT(reject(client, "omfFile.tracks", {{"file", utf8(dir.path() / "old.omf")}}), ContainsSubstring("1.0"));
}

namespace
{
	namespace cd = gnubase::cd;

	// An audio CD whose every sample tells its frame and channel apart. The first reads of each sector from the disc
	// can come out wrong, as on a scratched disc, and its reads can fail. Its cache answers reads of the sectors it
	// read last again with what it read then, as most drives do.
	class FakeDrive final : public cd::Drive
	{
	public:
		int wrongReads = 0; // per sector
		bool failing = false;
		size_t cache = 0; // sectors

		static int16_t sampleAt(int64_t frame, int channel)
		{
			return static_cast<int16_t>((((frame * 7) + (int64_t{channel} * 1000)) % 65536) - 32768);
		}

		std::string id() const override { return "fake"; }

		std::vector<cd::Track> tracks() override { return {{1, 0, 10}, {2, 10, 30}}; }

		int64_t cacheSectors() const override { return static_cast<int64_t>(cache); }

		void read(int64_t start, int sectors, int16_t* samples) override
		{
			if (failing)
				throw std::runtime_error("the disc is scratched");
			for (int64_t sector = start; sector < start + sectors; ++sector)
			{
				const auto cached = std::find_if(m_cached.begin(), m_cached.end(),
					[sector](const std::pair<int64_t, int>& entry) { return entry.first == sector; });
				int error = 0;
				if (cached != m_cached.end())
				{
					error = cached->second;
					m_cached.erase(cached);
				}
				else if (const int reads = m_reads[sector]++; reads < wrongReads)
				{
					error = reads + 1;
				}
				m_cached.emplace_back(sector, error);
				if (m_cached.size() > cache)
					m_cached.pop_front();
				for (int64_t frame = sector * cd::g_framesPerSector; frame < (sector + 1) * cd::g_framesPerSector;
					++frame)
					for (int channel = 0; channel < 2; ++channel)
						*samples++ = static_cast<int16_t>(sampleAt(frame, channel) + error);
			}
		}

	private:
		// Only the job's thread reads.
		std::map<int64_t, int> m_reads;               // from the disc, by sector
		std::deque<std::pair<int64_t, int>> m_cached; // sectors and their errors, the one read last at the end
	};

	std::shared_ptr<FakeDrive> insertFakeDrive(Engine& engine)
	{
		auto drive = std::make_shared<FakeDrive>();
		engine.setCdDrives([drive] { return std::vector<std::shared_ptr<cd::Drive>>{drive}; });
		return drive;
	}

	// Whether the file holds the frames of the CD from frame on, as the drive has them.
	bool holdsCd(const fs::path& path, int64_t frame, int64_t frames)
	{
		const auto reader = AudioFileReader::open(utf8(path));
		if (reader->info().sampleRate != 44100.0 || reader->info().channels != 2 || reader->info().frames != frames)
			return false;
		std::vector<float> samples(static_cast<size_t>(frames) * 2);
		reader->read(samples.data(), static_cast<size_t>(frames));
		for (int64_t i = 0; i < frames; ++i)
			for (int channel = 0; channel < 2; ++channel)
				if (samples[static_cast<size_t>((i * 2) + channel)] !=
					static_cast<float>(FakeDrive::sampleAt(frame + i, channel)) / 32768.0f)
					return false;
		return true;
	}

	Json importCd(Client& client, Json parameters)
	{
		parameters["drive"] = "fake";
		const Json started = run(client, "audioCd.import", std::move(parameters));
		return waitForJob(client, started.at("job").at("id").get<uint64_t>());
	}
}

TEST_CASE("An enhanced CD's last audio track ends before the gap to the data session", "[unit]")
{
	// Two audio tracks, a data track in a second session and the lead-out.
	const std::vector<cd::Track> tracks =
		cd::audioTracks({{1, 0, false}, {2, 15000, false}, {3, 15000 + 20000 + 11400, true}, {0xAA, 60000, false}});
	REQUIRE(tracks.size() == 2);
	CHECK((tracks[0].number == 1 && tracks[0].start == 0 && tracks[0].sectors == 15000));
	CHECK((tracks[1].number == 2 && tracks[1].start == 15000 && tracks[1].sectors == 20000));

	// A data track first, as on a mixed-mode CD, takes nothing from the audio after it.
	const std::vector<cd::Track> mixed = cd::audioTracks({{1, 0, true}, {2, 3000, false}, {0xAA, 9000, false}});
	REQUIRE(mixed.size() == 1);
	CHECK((mixed[0].number == 2 && mixed[0].start == 3000 && mixed[0].sectors == 6000));
}

TEST_CASE("audioCd.import copies CD tracks into WAV files and imports them onto new tracks", "[integration]")
{
	SavedProject song;
	insertFakeDrive(song.engine);
	CHECK(run(song.client, "audioCd.drives").at("drives") == Json::parse(R"([{"id": "fake"}])"));
	CHECK(run(song.client, "audioCd.tracks", {{"drive", "fake"}}).at("tracks") ==
		Json::parse(R"([{"number": 1, "length": 5880}, {"number": 2, "length": 17640}])"));

	// A section of track 2, which starts inside a sector and runs over several reads, and track 1 under a name.
	const Json job = importCd(song.client,
		{{"tracks", {{{"number", 2}, {"start", 1000}, {"end", 16000}}, {{"number", 1}, {"name", "Intro"}}}},
			{"position", 96000}});
	REQUIRE(job.at("state") == "done");
	const Json& result = job.at("result");
	CHECK(result.at("files") == Json::array({utf8(song.media / "Track 02.wav"), utf8(song.media / "Intro.wav")}));
	CHECK(holdsCd(song.media / "Track 02.wav", 5880 + 1000, 15000));
	CHECK(holdsCd(song.media / "Intro.wav", 0, 5880));

	const Json project = run(song.client, "project.get");
	REQUIRE(result.at("tracks").size() == 2);
	CHECK(byId(project.at("tracks"), result.at("tracks")[0]).at("name") == "Track 02");
	CHECK(byId(project.at("tracks"), result.at("tracks")[1]).at("name") == "Intro");
	for (const Json& event : result.at("events"))
		CHECK(byId(project.at("audioEvents"), event).at("position") == ticksAt(96000));
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Import audio files");
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get").at("tracks").empty());
}

TEST_CASE("audioCd.import in secure mode reads again from the disc until two reads agree", "[integration]")
{
	SavedProject song;
	// The hitpoint detection an import starts could end between the project snapshots compared below.
	run(song.client, "settings.set", {{"key", "editing.automaticHitpointDetection"}, {"value", false}});
	// The drive answers a read again from its cache, wrong as the first time, unless secure mode has read enough
	// other sectors in between: before track 2, and after the start of track 1, which starts the disc.
	auto drive = insertFakeDrive(song.engine);
	drive->wrongReads = 1;
	drive->cache = 8;
	REQUIRE(importCd(song.client, {{"tracks", {{{"number", 1}, {"name", "fast"}}}}}).at("state") == "done");
	CHECK(!holdsCd(song.media / "fast.wav", 0, 5880));
	REQUIRE(importCd(song.client, {{"tracks", {{{"number", 2}, {"name", "secure"}}}}, {"secure", true}}).at("state") ==
		"done");
	CHECK(holdsCd(song.media / "secure.wav", 5880, 17640));
	drive = insertFakeDrive(song.engine);
	drive->wrongReads = 1;
	drive->cache = 8;
	REQUIRE(importCd(song.client, {{"tracks", {{{"number", 1}, {"end", 2940}, {"name", "first"}}}}, {"secure", true}})
				.at("state") == "done");
	CHECK(holdsCd(song.media / "first.wav", 0, 2940));

	// Reads that never agree fail the job, which leaves no file and no track behind.
	drive->wrongReads = 1000;
	const Json before = run(song.client, "project.get");
	const Json job = importCd(song.client, {{"tracks", {{{"number", 2}, {"name", "scratched"}}}}, {"secure", true}});
	CHECK(job.at("state") == "failed");
	CHECK_THAT(job.at("error").get<std::string>(), ContainsSubstring("reads differently"));
	CHECK(!fs::exists(song.media / "scratched.wav"));
	CHECK(run(song.client, "project.get") == before);
}

TEST_CASE("audioCd.import of an unsaved project goes into its recordings folder, and it rejects what it can't do",
	"[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const auto drive = insertFakeDrive(engine);
	const Json job = importCd(client, {{"tracks", {{{"number", 1}, {"end", 100}}}}, {"clipsOnly", true}});
	REQUIRE(job.at("state") == "done");
	const fs::path file = dir.path() / "settings" / "Recordings" / "Track 01.wav";
	CHECK(job.at("result").at("files") == Json::array({utf8(file)}));
	CHECK(holdsCd(file, 0, 100));
	CHECK(run(client, "project.get").at("tracks").empty()); // the pool only

	CHECK_THAT(reject(client, "audioCd.tracks", {{"drive", "E:"}}), ContainsSubstring("no CD drive E:"));
	CHECK_THAT(reject(client, "audioCd.import", {{"drive", "fake"}, {"tracks", {{{"number", 3}}}}}),
		ContainsSubstring("no audio track 3"));
	for (const Json& range : {Json{{"number", 1}, {"end", 5881}}, Json{{"number", 1}, {"start", 10}, {"end", 10}}})
		CHECK_THAT(reject(client, "audioCd.import", {{"drive", "fake"}, {"tracks", {range}}}),
			ContainsSubstring("start must come before end"));
	CHECK_THAT(reject(client, "audioCd.import", {{"drive", "fake"}, {"tracks", {{{"number", 1}, {"name", "a/b"}}}}}),
		ContainsSubstring("can't contain /"));

	// A read that fails ends the job as failed and removes what it wrote.
	drive->failing = true;
	const Json failed = importCd(client, {{"tracks", {{{"number", 2}, {"name", "lost"}}}}});
	CHECK(failed.at("state") == "failed");
	CHECK_THAT(failed.at("error").get<std::string>(), ContainsSubstring("scratched"));
	CHECK(!fs::exists(dir.path() / "settings" / "Recordings" / "lost.wav"));
}
