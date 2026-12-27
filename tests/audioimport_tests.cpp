// SPDX-License-Identifier: GPL-3.0-or-later
// Audio file import (#92): audioFile.import puts audio files on tracks as events, copying, converting and splitting
// them on the way as the import options say. audioCd.import (#479) copies CD tracks from a fake drive and imports them.
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/resampler.h"
#include "engine/engine.h"
#include "engine/omf/omf.h"
#include "engine/omf/omfwriter.h"
#include "engine/time/tempomap.h"
#include "platform/audio/device.h"
#include "platform/cd/drive.h"
#include "testutils/heldjob.h"
#include "testutils/tempfolder.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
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

	// Runs audioFile.import, waits for its job and returns the import's result.
	Json importAudio(Client& client, Json parameters)
	{
		const Json started = run(client, "audioFile.import", std::move(parameters));
		REQUIRE(started.at("job").is_object());
		const Json job = waitForJob(client, started.at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		return job.at("result");
	}

	// Runs audioFile.import, waits for its job to fail and returns its error.
	std::string importFailed(Client& client, Json parameters)
	{
		const Json started = run(client, "audioFile.import", std::move(parameters));
		REQUIRE(started.at("job").is_object());
		const Json job = waitForJob(client, started.at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "failed");
		return job.at("error").get<std::string>();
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
	const Json result = importAudio(client, {{"files", files}, {"position", 96000}});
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
		const Json result = importAudio(client, {{"files", files}, {"position", 48000}, {"oneTrack", true}});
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
		const Json result = importAudio(client, {{"files", files}, {"track", track.at("id")}, {"oneTrack", true}});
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
		const Json result = importAudio(client, {{"files", files}, {"track", track.at("id")}, {"position", 48000}});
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
	const Json result = importAudio(song.client, {{"files", files}, {"convert", true}});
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
	const Json result = importAudio(song.client, {{"files", files}});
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
	const Json copied = importAudio(song.client, {{"files", {files[0]}}, {"copy", true}});
	CHECK(copied.at("job").is_null());
	CHECK(byId(run(song.client, "project.get").at("media"), copied.at("media")[0]).at("path") ==
		utf8(song.media / "song-2.wav"));
	const Json converted = importAudio(song.client, {{"files", {files[1]}}, {"convert", true}});
	CHECK(byId(run(song.client, "project.get").at("media"), converted.at("media")[0]).at("sampleRate") == 48000.0);

	// So does the pool's Import Medium.
	const Json pooled = importAudio(song.client, {{"files", {files[0]}}, {"clipsOnly", true}});
	CHECK(byId(run(song.client, "project.get").at("media"), pooled.at("media")[0]).at("path") ==
		utf8(song.media / "song-3.wav"));
}

TEST_CASE("audioFile.import converts AAC files in M4A containers and ADTS streams to WAV files at their length",
	"[integration]")
{
	SavedProject song;
	fs::create_directories(song.library);
	fs::copy_file(dataFile("aac-stereo-48000.m4a"), song.library / "voice.m4a");
	fs::copy_file(dataFile("aac-stereo-44100.aac"), song.library / "raw.aac");
	const std::vector<std::string> files{utf8(song.library / "voice.m4a"), utf8(song.library / "raw.aac")};
	const Json result = importAudio(song.client, {{"files", files}});
	const Json project = run(song.client, "project.get");

	// As the MP3 and Ogg Vorbis files: 32-bit float WAV files at their own sample rate with the signal they decode to,
	// without the encoder's delay and padding; the clips and tracks keep the names of the files imported.
	const std::vector<std::pair<double, int64_t>> expected{{48000.0, 12000}, {44100.0, 11264}};
	for (size_t i = 0; i < files.size(); ++i)
	{
		const std::string stem = fs::u8path(files[i]).stem().u8string();
		INFO(stem);
		const std::string wav = utf8(song.media / (stem + ".wav"));
		const Json media = byId(project.at("media"), result.at("media")[i]);
		CHECK(media.at("path") == wav);
		CHECK(media.at("sampleRate") == expected[i].first);
		CHECK(media.at("length") == expected[i].second);
		const AudioFileInfo info = AudioFileReader::open(wav)->info();
		CHECK(info.format == AudioFormat::Wav);
		CHECK(info.sampleFormat == SampleFormat::Float32);
		CHECK(info.frames == expected[i].second);
		CHECK(readAll(wav) == readAll(files[i]));
		const Json event = byId(project.at("audioEvents"), result.at("events")[i]);
		CHECK(byId(project.at("clips"), event.at("clip")).at("name") == stem);
	}

	// A file that is cut off fails the import with the reason, and leaves nothing behind.
	std::vector<char> cut(fs::file_size(song.library / "voice.m4a") / 2);
	std::ifstream(song.library / "voice.m4a", std::ios::binary)
		.read(cut.data(), static_cast<std::streamsize>(cut.size()));
	std::ofstream(song.library / "cut.m4a", std::ios::binary)
		.write(cut.data(), static_cast<std::streamsize>(cut.size()));
	CHECK_THAT(importFailed(song.client, {{"files", {utf8(song.library / "cut.m4a")}}}), ContainsSubstring("cut off"));
	CHECK(!fs::exists(song.media / "cut.wav"));
}

TEST_CASE(
	"each speaker of a 5.1 bus plays its own channel of imported Ogg Vorbis and AAC files (#3117)", "[integration]")
{
	SavedProject song;
	const std::string name = GENERATE("surround-51.ogg", "aac-surround-51.m4a", "aac-surround-51.aac");
	CAPTURE(name);
	constexpr std::array<double, 6> amplitudes{0.05, 0.1, 0.15, 0.4, 0.2, 0.25};  // L R C LFE Ls Rs
	const auto margin = [](size_t channel) { return channel == 3 ? 0.1 : 0.01; }; // libvorbis raises LFE
	const auto amplitude = [](const std::vector<float>& samples, size_t channels, size_t channel)
	{
		REQUIRE(samples.size() >= 44000 * channels);
		double sum = 0.0;
		for (size_t frame = 4000; frame < 44000; ++frame) // 50 periods
			sum += std::pow(static_cast<double>(samples[(frame * channels) + channel]), 2.0);
		return std::sqrt(sum / 20000.0);
	};
	run(song.client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const Json bus =
		run(song.client, "bus.add", {{"direction", "output"}, {"format", "5.1"}, {"name", "Speakers"}}).at("bus");
	const Json added = run(song.client, "track.add", {{"type", "audio"}, {"format", "5.1"}, {"name", "Surround"}});
	run(song.client, "channel.set", {{"channel", added.at("channel").at("id")}, {"output", bus.at("id")}});
	importAudio(song.client, {{"files", {dataFile(name.c_str())}}, {"track", added.at("track").at("id")}});
	const Json started = run(song.client, "mixdown.export",
		{{"folder", utf8(song.dir.path())}, {"name", "mix"}, {"channels", {bus.at("id")}}, {"start", 0}, {"end", 48000},
			{"sampleFormat", "float32"}});
	const Json job = waitForJob(song.client, started.at("job").at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const std::vector<float> played = readAll(job.at("result").at("files").at(0).at("path").get<std::string>());
	for (size_t channel = 0; channel < amplitudes.size(); ++channel)
	{
		INFO("channel " << channel);
		CHECK(std::abs(amplitude(played, 6, channel) - amplitudes.at(channel)) < margin(channel));
	}

	// Split files are named after the speaker that they have.
	const Json split = importAudio(song.client, {{"files", {dataFile(name.c_str())}}, {"splitChannels", true}});
	REQUIRE(split.at("media").size() == 6);
	const Json media = run(song.client, "project.get").at("media");
	const std::array<const char*, 6> speakers{"-L.wav", "-R.wav", "-C.wav", "-LFE.wav", "-Ls.wav", "-Rs.wav"};
	for (size_t channel = 0; channel < speakers.size(); ++channel)
	{
		const std::string path = byId(media, split.at("media")[channel]).at("path").get<std::string>();
		INFO(path);
		CHECK(path == utf8(song.media / (fs::u8path(name).stem().u8string() + speakers.at(channel))));
		CHECK(std::abs(amplitude(readAll(path), 1, 0) - amplitudes.at(channel)) < margin(channel));
	}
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
	CHECK_THAT(
		importFailed(client, {{"files", {files[0], utf8(dir.path() / "gone.wav")}}}), ContainsSubstring("gone.wav"));
	CHECK(run(client, "project.get") == empty);
	CHECK(run(client, "history.get").at("steps").empty());
	CHECK(!fs::exists(recordings / "sine440.wav"));

	// Like the recordings of an unsaved project, they go into Recordings in the settings folder.
	const Json result = importAudio(client, {{"files", files}, {"oneTrack", true}});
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
	CHECK_THAT(importFailed(client, {{"files", {dataFile("sine440.mp3")}}}), ContainsSubstring("no folder"));
	CHECK(run(client, "project.get") == before);
}

TEST_CASE(
	"converted imports of an unsaved project stay in Recordings when it closes without saving (#611)", "[integration]")
{
	const test::TempDir dir;
	const fs::path recordings = dir.path() / "settings" / "Recordings";
	const std::string mp3 = dataFile("sine440.mp3");
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
		Client client(engine);
		const Json result = importAudio(client, {{"files", {mp3}}});
		REQUIRE(result.at("media").size() == 1);
		CHECK(byId(run(client, "project.get").at("media"), result.at("media")[0]).at("path") ==
			utf8(recordings / "sine440.wav"));
		CHECK(fs::exists(recordings / "sine440.wav"));

		// Closing the unsaved project deletes nothing.
		run(client, "project.new");
		CHECK(fs::exists(recordings / "sine440.wav"));
	}
	CHECK(fs::exists(recordings / "sine440.wav"));
	CHECK(readAll(utf8(recordings / "sine440.wav")) == readAll(mp3));
}

TEST_CASE("audioFile.import splits channels into mono files on tracks of their own", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "room.wav", 1000, 2);
	writeFile(song.library / "voice.wav", 1000, 1);
	writeFile(song.library / "surround.wav", 1000, 6);
	const Json files = {
		utf8(song.library / "room.wav"), utf8(song.library / "voice.wav"), utf8(song.library / "surround.wav")};
	const Json result = importAudio(song.client, {{"files", files}, {"splitChannels", true}});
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
	const Json placed = importAudio(song.client,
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
	const Json result = importAudio(song.client, parameters);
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
	const Json result = importAudio(song.client,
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
	const Json plain = importAudio(
		song.client, {{"files", {utf8(song.library / "hall.wav")}}, {"splitChannels", true}, {"clipsOnly", true}});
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
	const Json result = importAudio(
		song.client, {{"files", {utf8(song.library / "room.wav")}}, {"splitChannels", true}, {"convert", true}});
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
	const Json result = importAudio(song.client, {{"files", files}, {"copy", true}});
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
	CHECK_THAT(importFailed(client, {{"files", {utf8(dir.path() / "gone.wav")}}}), ContainsSubstring("gone.wav"));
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
	CHECK_THAT(importFailed(client, {{"files", {slow, utf8(dir.path() / "gone.wav")}}, {"convert", true}}),
		ContainsSubstring("gone.wav"));
	CHECK(run(client, "project.get") == before);
	CHECK(!fs::exists(folder / "Audio" / "slow.wav"));
}

TEST_CASE("audioFile.import converts as a job and adds the import as one undo step when it finishes", "[integration]")
{
	SavedProject song;
	run(song.client, "settings.set", {{"key", "editing.automaticHitpointDetection"}, {"value", false}});
	const std::string mp3 = dataFile("sine440.mp3");
	gnubase::test::HeldJob held(song.engine, "audioFile.import");
	const Json started = run(song.client, "audioFile.import", {{"files", {mp3}}});
	REQUIRE(started.at("job").is_object());
	CHECK(started.at("job").at("kind") == "audioFile.import");
	const uint64_t id = started.at("job").at("id").get<uint64_t>();
	REQUIRE(held.waitUntilHeld());
	// While the job runs, nothing is imported and there is no undo step.
	CHECK(run(song.client, "project.get").at("media").empty());
	CHECK(run(song.client, "project.get").at("tracks").empty());
	CHECK(run(song.client, "history.get").at("steps").empty());
	REQUIRE(held.release());

	const Json job = waitForJob(song.client, id);
	REQUIRE(job.at("state") == "done");
	const Json& result = job.at("result");
	REQUIRE(result.at("media").size() == 1);
	REQUIRE(result.at("events").size() == 1);
	CHECK(result.at("job").is_null());
	const std::string wav = utf8(song.media / "sine440.wav");
	CHECK(byId(run(song.client, "project.get").at("media"), result.at("media")[0]).at("path") == wav);
	CHECK(AudioFileReader::open(wav)->info().format == AudioFormat::Wav);
	CHECK(run(song.client, "history.get").at("steps").size() == 1);
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Import audio files");
}

TEST_CASE("audioFile.import starts events from media files tagged as drums or effects Independent", "[integration]")
{
	const test::TempDir dir;
	const fs::path loops = dir.path() / "loops";
	const fs::path settings = dir.path() / "settings";
	writeFile(loops / "Drums.wav", 4800, 1);
	writeFile(loops / "FX.wav", 4800, 1);
	writeFile(loops / "Hats.wav", 4800, 1);
	writeFile(loops / "Bass.wav", 4800, 1);
	writeFile(loops / "Plain.wav", 4800, 1);
	Engine engine(gnubase::audio::makeBackends(), settings);
	Client client(engine);
	const Json scan = run(client, "mediaLibrary.scan", {{"folder", loops.u8string()}});
	const Json scanned = test::waitForJob(client, scan.at("job").at("id").get<uint64_t>());
	REQUIRE(scanned.at("state") == "done");
	const auto tag = [&](const char* file, Json attributes)
	{
		run(client, "mediaLibrary.setAttributes",
			{{"files", {utf8(loops / file)}}, {"attributes", std::move(attributes)}});
	};
	tag("Drums.wav", {{"category", "Drum&Percussion"}});
	tag("FX.wav", {{"category", "FX"}});
	tag("Hats.wav", {{"category", "Loops"}, {"subCategory", "Drums"}});
	tag("Bass.wav", {{"category", "Bass"}});

	const std::vector<std::string> files = {utf8(loops / "Drums.wav"), utf8(loops / "FX.wav"), utf8(loops / "Hats.wav"),
		utf8(loops / "Bass.wav"), utf8(loops / "Plain.wav")};
	const Json result = importAudio(client, {{"files", files}});
	REQUIRE(result.at("events").size() == files.size());
	const Json project = run(client, "project.get");
	for (size_t i = 0; i < files.size(); ++i)
	{
		INFO(files[i]);
		const Json event = byId(project.at("audioEvents"), result.at("events")[i]);
		CHECK(event.at("globalTranspose") == (i < 3 ? "independent" : "follow"));
	}
	// Taking the tags away gives Follow again.
	tag("Drums.wav", {{"category", nullptr}});
	tag("FX.wav", {{"category", "Effects"}});
	tag("Hats.wav", {{"subCategory", ""}});
	const Json again = importAudio(client, {{"files", {files[0], files[1], files[2]}}});
	REQUIRE(again.at("events").size() == 3);
	const Json updated = run(client, "project.get");
	CHECK(byId(updated.at("audioEvents"), again.at("events")[0]).at("globalTranspose") == "follow");
	CHECK(byId(updated.at("audioEvents"), again.at("events")[1]).at("globalTranspose") == "independent");
	CHECK(byId(updated.at("audioEvents"), again.at("events")[2]).at("globalTranspose") == "follow");
}

TEST_CASE("audioFile.import starts events from files tagged in an in-memory media library Independent", "[integration]")
{
	const test::TempDir dir;
	const fs::path loops = dir.path() / "loops";
	writeFile(loops / "Drums.wav", 4800, 1);
	// No settings folder: the media library is kept in memory, and its tags still count.
	Engine engine;
	Client client(engine);
	const Json scan = run(client, "mediaLibrary.scan", {{"folder", loops.u8string()}});
	const Json scanned = test::waitForJob(client, scan.at("job").at("id").get<uint64_t>());
	REQUIRE(scanned.at("state") == "done");
	run(client, "mediaLibrary.setAttributes",
		{{"files", {utf8(loops / "Drums.wav")}}, {"attributes", {{"category", "FX Loops"}}}});
	const Json result = importAudio(client, {{"files", {utf8(loops / "Drums.wav")}}});
	REQUIRE(result.at("events").size() == 1);
	const Json event = byId(run(client, "project.get").at("audioEvents"), result.at("events")[0]);
	CHECK(event.at("globalTranspose") == "independent");
}

TEST_CASE("a cancelled conversion removes its partial file and adds no undo step", "[integration]")
{
	SavedProject song;
	run(song.client, "settings.set", {{"key", "editing.automaticHitpointDetection"}, {"value", false}});
	// Several conversion pieces, so that a partial file is written before the job is cancelled.
	writeFile(song.library / "long.wav", 200000, 2, 44100.0);
	const fs::path output = song.media / "long.wav";
	struct State
	{
		std::mutex mutex;
		std::condition_variable changed;
		int seen = 0;
		bool held = false;
		bool released = false;
	};
	const auto state = std::make_shared<State>();
	song.engine.setJobProgressHook(
		[state](uint64_t, const std::string& kind)
		{
			if (kind != "audioFile.import")
				return;
			std::unique_lock lock(state->mutex);
			++state->seen;
			if (state->seen != 2)
				return;
			state->held = true;
			state->changed.notify_all();
			state->changed.wait(lock, [&state] { return state->released; });
		});
	struct ClearHook
	{
		Engine& engine;
		~ClearHook() { engine.setJobProgressHook({}); }
	} const clear{song.engine};

	const Json started =
		run(song.client, "audioFile.import", {{"files", {utf8(song.library / "long.wav")}}, {"convert", true}});
	const uint64_t id = started.at("job").at("id").get<uint64_t>();
	{
		std::unique_lock lock(state->mutex);
		REQUIRE(state->changed.wait_for(lock, std::chrono::seconds(30), [&state] { return state->held; }));
	}
	// Part of the output file is there while the conversion runs.
	REQUIRE(fs::exists(output));
	CHECK(run(song.client, "job.cancel", {{"job", id}}).at("job").at("state") == "running");
	{
		const std::scoped_lock lock(state->mutex);
		state->released = true;
	}
	state->changed.notify_all();

	const Json job = waitForJob(song.client, id);
	CHECK(job.at("state") == "cancelled");
	CHECK(!fs::exists(output));
	CHECK(run(song.client, "project.get").at("media").empty());
	CHECK(run(song.client, "project.get").at("audioEvents").empty());
	CHECK(run(song.client, "history.get").at("steps").empty());
}

namespace
{
	// The OMF import's files (#202) are written by the export's writer in both byte orders and with references in
	// the object or in a reference list, whose ID comes before or after the value, as files in the wild have them.
	using OmfWriter = gnubase::engine::omf::Writer;

	std::vector<uint8_t> fileBytes(const fs::path& path)
	{
		std::ifstream in(path, std::ios::binary);
		return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
	}

	// A composition of three tracks: "Dialog" at 25 frames per second with a filler, an effect on a clip of the
	// embedded kick through its master mob, a transition and a nested scope with a clip of the snare file next to the
	// OMF file; a video track; and a track without a name at 48 kHz with a clip longer than the kick. The hat file next
	// to the OMF file is one no clip plays.
	void writeOmf(const fs::path& path, const std::vector<uint8_t>& kick, bool bigEndian, bool referenceLists,
		bool wideOffsets = false, bool objectFirst = false, bool classLast = false,
		bool referenceListAfterValue = false, bool large = false)
	{
		OmfWriter omf(bigEndian, referenceLists, wideOffsets, objectFirst, classLast, referenceListAfterValue, large);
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
		const uint32_t hat = fileMob(5, "hat", 48000, 4800);
		const uint32_t hatLocator = omf.add("DOSL");
		omf.text(hatLocator, "OMFI:DOSL:PathName", R"(D:\Mixes\Audio Files\hat.wav)");
		omf.references(hat, "OMFI:MDES:Locator", {hatLocator});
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
			effect, "OMFI:EFFE:EffectSlots", {effectSlot(-1, clip(3, 5, 10)), effectSlot(1, clip(2, 0, 10))});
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

namespace
{
	// An OMF 2.0 file with a composition of tracks at 48 kHz whose clips play the file take.wav next to it.
	struct SimpleOmf : OmfWriter
	{
		uint32_t kind(const char* id)
		{
			const uint32_t definition = add("DDEF");
			text(definition, "OMFI:DDEF:DataKindID", id);
			return definition;
		}

		uint32_t component(const char* type, int64_t length, uint32_t dataKind)
		{
			const uint32_t object = add(type);
			reference(object, "OMFI:CPNT:DataKind", dataKind);
			integer(object, "OMFI:CPNT:Length", length);
			return object;
		}

		uint32_t component(const char* type, int64_t length) { return component(type, length, sound); }

		uint32_t clip(int64_t start, int64_t length)
		{
			const uint32_t object = component("SCLP", length);
			uid(object, "OMFI:SCLP:SourceID", 1);
			integer(object, "OMFI:SCLP:SourceTrackID", 1);
			integer(object, "OMFI:SCLP:StartTime", start);
			return object;
		}

		uint32_t slot(uint32_t editRate, int64_t track, const std::string& name, uint32_t segment)
		{
			const uint32_t object = add("MSLT");
			const uint32_t description = add("TRKD");
			integer(description, "OMFI:TRKD:TrackID", track);
			text(description, "OMFI:TRKD:TrackName", name);
			rate(object, "OMFI:MSLT:EditRate", editRate);
			reference(object, "OMFI:MSLT:TrackDesc", description);
			reference(object, "OMFI:MSLT:Segment", segment);
			return object;
		}

		// Tracks by name with their components, whose first one gives the kind, and others by edit rate.
		void composition(const std::vector<std::pair<std::string, std::vector<uint32_t>>>& tracks,
			const std::vector<std::pair<uint32_t, uint32_t>>& others = {})
		{
			std::vector<uint32_t> slots;
			for (const auto& [name, components] : tracks)
			{
				const uint32_t sequence = component("SEQU", 0, name == "V1" ? picture : sound);
				references(sequence, "OMFI:SEQU:Components", components);
				slots.push_back(slot(48000, static_cast<int64_t>(slots.size() + 1), name, sequence));
			}
			for (const auto& [editRate, segment] : others)
				slots.push_back(slot(editRate, static_cast<int64_t>(slots.size() + 1), "", segment));
			const uint32_t mob = add("CMOB");
			uid(mob, "OMFI:MOBJ:MobID", 2);
			references(mob, "OMFI:MOBJ:Slots", slots);
			const uint32_t take = add("SMOB");
			uid(take, "OMFI:MOBJ:MobID", 1);
			text(take, "OMFI:MOBJ:Name", "take");
			references(take, "OMFI:MOBJ:Slots", {slot(48000, 1, "", component("FILL", 48000))});
			const uint32_t description = add("WAVD");
			rate(description, "OMFI:MDFL:SampleRate", 48000);
			reference(take, "OMFI:SMOB:MediaDescription", description);
			const uint32_t locator = add("MACL");
			text(locator, "OMFI:MACL:FileName", "take.wav");
			references(description, "OMFI:MDES:Locator", {locator});
		}

		uint32_t sound = kind("omfi:data:Sound");
		uint32_t picture = kind("omfi:data:Picture");
		uint32_t timecode = kind("omfi:data:Timecode");
	};
}

TEST_CASE("omfFile.import puts the clips of an OMF file's audio tracks on new tracks", "[integration]")
{
	const bool bigEndian = GENERATE(false, true);
	// 0: references in the object; 1: reference lists, ID before the value; 2: ID after the object's first value.
	const int references = GENERATE(0, 1, 2);
	INFO("big-endian " << bigEndian << ", references " << references);
	const test::TempDir dir;
	writeFile(dir.path() / "source" / "kick.wav", 48000, 1);
	writeFile(dir.path() / "mix" / "snare.wav", 44100, 2, 44100.0);
	writeFile(dir.path() / "mix" / "hat.wav", 4800, 1);
	const std::vector<uint8_t> kick = fileBytes(dir.path() / "source" / "kick.wav");
	const std::string file = utf8(dir.path() / "mix" / "mix.omf");
	writeOmf(dir.path() / "mix" / "mix.omf", kick, bigEndian, references != 0, false, false, false, references == 2);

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
	// After a second of filler, 0.4 s of the kick from 0.3 s into the file: 0.2 s into the master clip, which starts
	// 0.1 s into the file; a clip's start counts in its own track's frames. The transition moves the snare back by 0.2
	// s. The last clip is cut at the kick's end.
	const std::vector<Expected> expected{
		{0, 48000 + 48000, 14400, 19200}, {0, 48000 + 57600, 0, 44100}, {1, 48000, 0, 48000}};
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
	CHECK(chosen.at("media").size() == 1);
	// importAllMedia also puts the snare, which no clip of the track plays, and the hat, which no clip plays at all,
	// into the pool; with no track, only those.
	const Json all = run(client, "omfFile.import", {{"file", file}, {"tracks", {2}}, {"importAllMedia", true}});
	REQUIRE(all.at("media").size() == 3);
	CHECK(byId(run(client, "project.get").at("media"), all.at("media")[2]).at("path") ==
		utf8(dir.path() / "mix" / "hat.wav"));
	const Json media =
		run(client, "omfFile.import", {{"file", file}, {"tracks", Json::array()}, {"importAllMedia", true}});
	CHECK(media.at("tracks").empty());
	CHECK(media.at("media").size() == 3);
	CHECK(media.at("events").empty());
}

TEST_CASE("omfFile.import reads 8-byte value offsets, reference list IDs before values, object-first references and "
		  "the form of files of 4 GiB or more",
	"[integration]")
{
	const bool bigEndian = GENERATE(false, true);
	// The form of files of 4 GiB or more (#2793): the 48-byte label and 8-byte offsets and lengths.
	const bool large = GENERATE(false, true);
	INFO("big-endian " << bigEndian << ", large " << large);
	const test::TempDir dir;
	writeFile(dir.path() / "source" / "kick.wav", 48000, 1);
	writeFile(dir.path() / "mix" / "snare.wav", 44100, 2, 44100.0);
	writeFile(dir.path() / "mix" / "hat.wav", 4800, 1);
	const std::vector<uint8_t> kick = fileBytes(dir.path() / "source" / "kick.wav");
	const std::string file = utf8(dir.path() / "mix" / "mix.omf");
	writeOmf(dir.path() / "mix" / "mix.omf", kick, bigEndian, true, true, true, true, false, large);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json result = run(client, "omfFile.import", {{"file", file}});
	REQUIRE(result.at("tracks").size() == 2);
	REQUIRE(result.at("events").size() == 3);
	// The embedded kick, written in two pieces.
	CHECK(fileBytes(dir.path() / "settings" / "Recordings" / "kick.wav") == kick);
	const Json project = run(client, "project.get");
	struct Expected
	{
		int64_t position;
		int64_t offset;
		int64_t length;
	};
	const std::vector<Expected> expected{{48000, 14400, 19200}, {57600, 0, 44100}, {0, 0, 48000}};
	for (size_t i = 0; i < expected.size(); ++i)
	{
		INFO("event " << i);
		const Json event = byId(project.at("audioEvents"), result.at("events")[i]);
		CHECK(event.at("position") == expected[i].position);
		CHECK(event.at("offset") == expected[i].offset);
		CHECK(event.at("length") == expected[i].length);
	}
}

TEST_CASE(
	"omfFile.import follows a selector's selected alternate and finds media named by a Mac locator", "[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "mix" / "take.wav", 48000, 1);
	SimpleOmf omf;
	const uint32_t selector = omf.component("SLCT", 48000);
	omf.reference(selector, "OMFI:SLCT:Selected", omf.clip(0, 48000));
	omf.references(selector, "OMFI:SLCT:Alternates", {omf.clip(24000, 48000)});
	omf.composition({{"Tour", {selector}}});
	const fs::path file = dir.path() / "mix" / "mix.omf";
	omf.save(file);

	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json result = run(client, "omfFile.import", {{"file", utf8(file)}});
	REQUIRE(result.at("tracks").size() == 1);
	REQUIRE(result.at("events").size() == 1);
	const Json project = run(client, "project.get");
	CHECK(byId(project.at("media"), result.at("media")[0]).at("path") == utf8(dir.path() / "mix" / "take.wav"));
	const Json event = byId(project.at("audioEvents"), result.at("events")[0]);
	CHECK(event.at("position") == 0);
	CHECK(event.at("offset") == 0);
	CHECK(event.at("length") == 48000);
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

	std::vector<uint8_t> unknown = fileBytes(dir.path() / "mix.omf");
	unknown[unknown.size() - 12] = 3;
	std::ofstream(dir.path() / "unknown.omf", std::ios::binary)
		.write(reinterpret_cast<const char*>(unknown.data()), static_cast<std::streamsize>(unknown.size()));
	CHECK_THAT(reject(client, "omfFile.tracks", {{"file", utf8(dir.path() / "unknown.omf")}}),
		ContainsSubstring("unknown version"));
}

TEST_CASE("omfFile.export writes audio tracks into an OMF 2.0 file that omfFile.import reads back", "[integration]")
{
	const bool embed = GENERATE(true, false);
	INFO("embedMedia " << embed);
	const test::TempDir dir;
	writeFile(dir.path() / "kick.wav", 48000, 1);
	writeFile(dir.path() / "snare.wav", 44100, 2, 44100.0);
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const auto clip = [&](const char* file, const char* name)
	{
		const Json media = run(client, "media.add", {{"path", utf8(dir.path() / file)}}).at("media").at("id");
		return run(client, "clip.add", {{"media", media}, {"name", name}}).at("clip").at("id");
	};
	const Json kick = clip("kick.wav", "Kick");
	const Json snare = clip("snare.wav", "Snare");
	const auto track = [&](const char* name)
	{
		return run(client, "track.add", {{"type", "audio"}, {"name", name}, {"timeBase", "linear"}})
			.at("track")
			.at("id");
	};
	const Json drums = track("Drums");
	const Json other = track("Other");
	const Json midi = run(client, "track.add", {{"type", "midi"}}).at("track").at("id");
	const auto event = [&](const Json& on, const Json& of, int64_t position, int64_t offset, int64_t length)
	{
		return run(client, "audioEvent.add",
			{{"track", on}, {"clip", of}, {"position", position}, {"offset", offset}, {"length", length}})
			.at("event")
			.at("id");
	};
	// The second kick on Drums cuts the snare (at 44.1 kHz) short; the muted kick on Other isn't exported.
	event(drums, kick, 48000, 4800, 24000);
	event(drums, snare, 96000, 0, 44100);
	event(drums, kick, 120000, 0, 48000);
	event(other, kick, 0, 0, 48000);
	run(client, "audioEvent.set", {{"event", event(other, kick, 48000, 0, 48000)}, {"mute", true}});

	const std::string file = utf8(dir.path() / "out" / "mix.omf");
	fs::create_directories(dir.path() / "out");
	CHECK(run(client, "omfFile.export", {{"file", file}, {"embedMedia", embed}}) == Json{{"tracks", 2}, {"events", 4}});
	// Only what lies between the locators, moved to the file's start.
	const std::string part = utf8(dir.path() / "out" / "part.omf");
	run(client, "omfFile.export",
		{{"file", part}, {"embedMedia", embed}, {"tracks", {drums}}, {"range", {{"start", 60000}, {"end", 132000}}}});
	CHECK_THAT(reject(client, "omfFile.export", {{"file", file}, {"tracks", {midi}}}),
		ContainsSubstring("isn't an audio track"));
	CHECK_THAT(reject(client, "omfFile.export", {{"file", file}, {"range", {{"start", 10}, {"end", 10}}}}),
		ContainsSubstring("range"));

	// Embedded media are written into the importing project's recordings folder, references point to the files.
	fs::remove(dir.path() / "kick.wav");
	if (embed)
		fs::remove(dir.path() / "snare.wav");
	Engine importing(gnubase::audio::makeBackends(), dir.path() / "importing");
	Client reader(importing);
	CHECK(run(reader, "omfFile.tracks", {{"file", file}}).at("tracks") ==
		Json::parse(R"([{"name": "Drums", "type": "audio", "clips": 3}, {"name": "Other", "type": "audio",
			"clips": 1}])"));
	if (!embed)
	{
		CHECK_THAT(reject(reader, "omfFile.import", {{"file", file}}), ContainsSubstring("kick"));
		writeFile(dir.path() / "kick.wav", 48000, 1);
	}
	const Json result = run(reader, "omfFile.import", {{"file", file}});
	const Json ranged = run(reader, "omfFile.import", {{"file", part}});
	const Json project = run(reader, "project.get");
	CHECK(byId(project.at("tracks"), result.at("tracks")[0]).at("name") == "Drums");
	CHECK(byId(project.at("tracks"), result.at("tracks")[1]).at("name") == "Other");
	const fs::path snarePath = embed ? dir.path() / "importing" / "Recordings" / "snare.wav" : dir.path() / "snare.wav";
	CHECK(byId(project.at("media"), result.at("media")[1]).at("path") == utf8(snarePath));
	struct Expected
	{
		Json track;
		int64_t position;
		int64_t offset;
		int64_t length;
	};
	const std::vector<Expected> expected{{result.at("tracks")[0], 48000, 4800, 24000},
		{result.at("tracks")[0], 96000, 0, 22050}, {result.at("tracks")[0], 120000, 0, 48000},
		{result.at("tracks")[1], 0, 0, 48000}, {ranged.at("tracks")[0], 0, 16800, 12000},
		{ranged.at("tracks")[0], 36000, 0, 22050}, {ranged.at("tracks")[0], 60000, 0, 12000}};
	Json events = result.at("events");
	events.insert(events.end(), ranged.at("events").begin(), ranged.at("events").end());
	REQUIRE(events.size() == expected.size());
	for (size_t i = 0; i < expected.size(); ++i)
	{
		INFO("event " << i);
		const Json found = byId(project.at("audioEvents"), events[i]);
		CHECK(found.at("track") == expected[i].track);
		CHECK(found.at("position") == expected[i].position);
		CHECK(found.at("offset") == expected[i].offset);
		CHECK(found.at("length") == expected[i].length);
	}
}

namespace
{
	// An engine with clips of media files in a folder and linear audio tracks, which exports OMF files into it and
	// imports them into another engine.
	struct OmfExport
	{
		test::TempDir dir;
		Engine engine{gnubase::audio::makeBackends(), dir.path() / "settings"};
		Client client{engine};
		Engine importing{gnubase::audio::makeBackends(), dir.path() / "importing"};
		Client reader{importing};

		Json clip(const char* file)
		{
			const Json media = run(client, "media.add", {{"path", utf8(dir.path() / file)}}).at("media").at("id");
			return run(client, "clip.add", {{"media", media}, {"name", file}}).at("clip").at("id");
		}

		Json track()
		{
			return run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
		}

		Json event(const Json& on, const Json& of, int64_t position, int64_t offset, int64_t length)
		{
			return run(client, "audioEvent.add",
				{{"track", on}, {"clip", of}, {"position", position}, {"offset", offset}, {"length", length}})
				.at("event")
				.at("id");
		}

		// The events the export of a track with options plays, as omfFile.import puts them on tracks.
		Json imported(const Json& track, Json options = Json::object())
		{
			const fs::path file = dir.path() / "out.omf";
			options["file"] = utf8(file);
			options["tracks"] = Json::array({track});
			if (!options.contains("embedMedia"))
				options["embedMedia"] = false;
			run(client, "omfFile.export", options);
			const Json result = run(reader, "omfFile.import", {{"file", utf8(file)}});
			const Json project = run(reader, "project.get");
			Json events = Json::array();
			for (const Json& id : result.at("events"))
				events.push_back(byId(project.at("audioEvents"), id));
			return events;
		}

		// The same as [position, offset, length] each.
		Json exported(const Json& track, const Json& options = Json::object())
		{
			Json events = Json::array();
			for (const Json& found : imported(track, options))
				events.push_back({found.at("position"), found.at("offset"), found.at("length")});
			return events;
		}
	};
}

TEST_CASE("omfFile.export plays where events overlap what the stack plays, as playback does", "[integration]")
{
	OmfExport f;
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	const Json clip = f.clip("long.wav");

	// A short event added over a long one cuts a gap into it; the long one plays on after it.
	const Json over = f.track();
	f.event(over, clip, 0, 0, 96000);
	f.event(over, clip, 24000, 0, 24000);
	CHECK(f.exported(over) == Json::parse("[[0, 0, 24000], [24000, 0, 24000], [48000, 48000, 48000]]"));

	// An earlier-starting event brought to the front plays over a later-starting one.
	const Json front = f.track();
	const Json first = f.event(front, clip, 0, 0, 48000);
	f.event(front, clip, 24000, 0, 48000);
	run(f.client, "event.toFront", {{"events", {first}}});
	CHECK(f.exported(front) == Json::parse("[[0, 0, 48000], [48000, 24000, 24000]]"));

	// A muted event in front hides nothing when treated as deleted, else it silences what lies behind it.
	const Json muted = f.track();
	f.event(muted, clip, 0, 0, 96000);
	run(f.client, "audioEvent.set", {{"event", f.event(muted, clip, 24000, 0, 24000)}, {"mute", true}});
	CHECK(f.exported(muted) == Json::parse("[[0, 0, 96000]]"));
	run(f.client, "settings.set", {{"key", "editing.treatMutedAudioLikeDeleted"}, {"value", false}});
	CHECK(f.exported(muted) == Json::parse("[[0, 0, 24000], [48000, 48000, 48000]]"));
}

TEST_CASE("omfFile.export cuts events to their part, leaves out a muted part's and exports no track for none",
	"[integration]")
{
	OmfExport f;
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	const Json clip = f.clip("long.wav");
	const Json track = f.track();
	const Json first = f.event(track, clip, 0, 0, 48000);
	const Json second = f.event(track, clip, 60000, 0, 12000);
	const Json part = run(f.client, "event.toPart", {{"events", {first, second}}}).at("events").at(0);
	run(f.client, "event.resize", {{"events", {part}}, {"edge", "start"}, {"delta", 12000}});
	run(f.client, "event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", -6000}});
	CHECK(f.exported(track) == Json::parse("[[12000, 12000, 36000], [60000, 0, 6000]]"));
	run(f.client, "event.set", {{"events", {part}}, {"mute", true}});
	CHECK(f.exported(track) == Json::array());

	CHECK(run(f.client, "omfFile.export", {{"file", utf8(f.dir.path() / "none.omf")}, {"tracks", Json::array()}}) ==
		Json{{"tracks", 0}, {"events", 0}});
	CHECK(run(f.reader, "omfFile.tracks", {{"file", utf8(f.dir.path() / "none.omf")}}).at("tracks").empty());
}

TEST_CASE("omfFile.export describes media by their header and embeds AIFF and other formats as WAV", "[integration]")
{
	OmfExport f;
	writeFile(f.dir.path() / "kick.wav", 4800, 1);
	writeFile(f.dir.path() / "snare.aif", 4800, 2, 48000.0, AudioFormat::Aiff, SampleFormat::Int16);
	writeFile(f.dir.path() / "hat.flac", 4800, 1, 48000.0, AudioFormat::Flac, SampleFormat::Int16);
	const Json track = f.track();
	f.event(track, f.clip("kick.wav"), 0, 0, 4800);
	f.event(track, f.clip("snare.aif"), 4800, 0, 4800);
	f.event(track, f.clip("hat.flac"), 9600, 0, 4800);
	const std::vector<uint8_t> snare = fileBytes(f.dir.path() / "snare.aif");
	const std::vector<float> hat = readAll(utf8(f.dir.path() / "hat.flac"));

	// The media descriptors' Summary holds the media file's header up to its samples, also when it is referenced.
	const fs::path references = f.dir.path() / "references.omf";
	run(f.client, "omfFile.export", {{"file", utf8(references)}, {"embedMedia", false}});
	const std::vector<uint8_t> written = fileBytes(references);
	const auto contains = [&written](const std::vector<uint8_t>& bytes)
	{ return std::search(written.begin(), written.end(), bytes.begin(), bytes.end()) != written.end(); };
	const auto headerOf = [](const std::vector<uint8_t>& file, const char* samples)
	{
		const auto chunk = std::search(file.begin(), file.end(), samples, samples + 4);
		REQUIRE(chunk != file.end());
		return std::vector<uint8_t>(file.begin(), chunk + 8);
	};
	CHECK(contains(headerOf(fileBytes(f.dir.path() / "kick.wav"), "data")));
	CHECK(contains(headerOf(snare, "SSND")));
	// So does whether the media are in the file (IsOMFI), embedded or not.
	const std::string isOmfi = "OMFI:MDFL:IsOMFI";
	CHECK(contains({isOmfi.begin(), isOmfi.end()}));

	// Mob IDs are each export's own: a second export of the same project differs.
	run(f.client, "omfFile.export", {{"file", utf8(f.dir.path() / "again.omf")}, {"embedMedia", false}});
	CHECK(fileBytes(f.dir.path() / "again.omf") != written);

	// Embedded, the AIFF file comes back as it was and the FLAC file as a WAV file of the media.
	const fs::path embedded = f.dir.path() / "embedded.omf";
	run(f.client, "omfFile.export", {{"file", utf8(embedded)}});
	const std::vector<uint8_t> embeddedBytes = fileBytes(embedded);
	CHECK(std::search(embeddedBytes.begin(), embeddedBytes.end(), isOmfi.begin(), isOmfi.end()) != embeddedBytes.end());
	fs::remove(f.dir.path() / "snare.aif");
	fs::remove(f.dir.path() / "hat.flac");
	const Json result = run(f.reader, "omfFile.import", {{"file", utf8(embedded)}});
	const Json project = run(f.reader, "project.get");
	REQUIRE(result.at("media").size() == 3);
	const fs::path snarePath =
		fs::u8path(byId(project.at("media"), result.at("media")[1]).at("path").get<std::string>());
	CHECK(snarePath.parent_path() == f.dir.path() / "importing" / "Recordings");
	CHECK(fileBytes(snarePath) == snare);
	const fs::path hatPath = fs::u8path(byId(project.at("media"), result.at("media")[2]).at("path").get<std::string>());
	CHECK(hatPath.parent_path() == f.dir.path() / "importing" / "Recordings");
	CHECK(hatPath.extension() == ".wav");
	CHECK(readAll(utf8(hatPath)) == hat);

	// An export that fails, as with an embedded media file gone, is refused and leaves no file behind.
	const fs::path failed = f.dir.path() / "failed.omf";
	CHECK_THAT(reject(f.client, "omfFile.export", {{"file", utf8(failed)}}), ContainsSubstring("snare"));
	CHECK(!fs::exists(failed));
}

TEST_CASE("omfFile.export writes the events' fades into its clips and omfFile.import reads them back", "[integration]")
{
	OmfExport f;
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	const Json clip = f.clip("long.wav");
	const Json track = f.track();
	const Json event = f.event(track, clip, 0, 0, 48000);
	run(f.client, "audioEvent.setFades",
		{{"event", event}, {"fadeIn", {{"length", 4800}, {"shape", "linear"}}},
			{"fadeOut", {{"length", 2400}, {"shape", "equalPower"}}}});
	const auto fades = [](const Json& found)
	{ return Json{found.at("fadeIn").at("length"), found.at("fadeOut").at("length")}; };

	// Use Fade Curves: a linear fade is one of the amplitude, an equal power one of the power.
	Json events = f.imported(track);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("fadeIn") == Json{{"length", 4800}, {"shape", "linear"}});
	CHECK(events[0].at("fadeOut") == Json{{"length", 2400}, {"shape", "equalPower"}});
	// S-curve (-6 dB half way) and exponential fades come closest to one of the amplitude, logarithmic ones to one of
	// the power.
	for (const auto& [shape, comesBack] : std::vector<std::pair<const char*, const char*>>{
			 {"sCurve", "linear"}, {"exponential", "linear"}, {"logarithmic", "equalPower"}})
	{
		INFO(shape);
		run(f.client, "audioEvent.setFades", {{"event", event}, {"fadeIn", {{"length", 4800}, {"shape", shape}}}});
		CHECK(f.imported(track).at(0).at("fadeIn").at("shape") == comesBack);
	}
	run(f.client, "audioEvent.setFades", {{"event", event}, {"fadeIn", {{"length", 4800}, {"shape", "linear"}}}});
	// Without it, and where the export cuts the event, the cut end has no fade.
	events = f.imported(track, {{"fades", false}});
	CHECK(fades(events.at(0)) == Json{0, 0});
	events = f.imported(track, {{"range", {{"start", 2400}, {"end", 96000}}}});
	CHECK(fades(events.at(0)) == Json{0, 2400});
	f.event(track, clip, 40000, 0, 24000); // in front of the first event's end
	events = f.imported(track);
	REQUIRE(events.size() == 2);
	CHECK(fades(events[0]) == Json{4800, 0});
	CHECK(fades(events[1]) == Json{0, 0});
}

TEST_CASE(
	"omfFile.export writes crossfades as transitions, which omfFile.import makes crossfades again", "[integration]")
{
	OmfExport f;
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	const Json clip = f.clip("long.wav");
	const auto fades = [](const Json& found)
	{ return Json{found.at("fadeIn").at("length"), found.at("fadeOut").at("length")}; };
	const auto setFades = [&f](const Json& event)
	{
		run(f.client, "audioEvent.setFades",
			{{"event", event}, {"fadeIn", {{"length", 2400}, {"shape", "linear"}}},
				{"fadeOut", {{"length", 1200}, {"shape", "linear"}}}});
	};

	// The later event in front: its fade in plays until a crossfade from the earlier one replaces it.
	const Json later = f.track();
	const Json a = f.event(later, clip, 0, 0, 48000);
	const Json b = f.event(later, clip, 40000, 0, 24000);
	setFades(a);
	setFades(b);
	CHECK(fades(f.imported(later).at(1)) == Json{2400, 1200});
	run(f.client, "crossfade.set", {{"from", a}, {"to", b}});
	// Both play the overlap, with the crossfade in place of the fades there.
	const auto crossfaded = [&fades](const Json& events, const Json& crossfade)
	{
		REQUIRE(events.size() == 2);
		CHECK(events[0].at("length") == 48000);
		CHECK(events[1].at("position") == 40000);
		CHECK(events[1].at("length") == 24000);
		CHECK(fades(events[0]) == Json{2400, 0});
		CHECK(fades(events[1]) == Json{0, 1200});
		INFO(events[1].at("crossfade").dump());
		CHECK(events[1].at("crossfade").at("from") == events[0].at("id"));
		for (const auto& [key, value] : crossfade.items())
			CHECK(events[1].at("crossfade").at(key) == value);
	};
	const Json equalGain = {{"mode", "equalGain"}, {"shape", "linear"}, {"length", 8000}, {"outLength", 8000}};
	crossfaded(f.imported(later), equalGain);
	run(f.client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalPower"}});
	crossfaded(f.imported(later), {{"mode", "equalPower"}});
	run(f.client, "crossfade.set",
		{{"from", a}, {"to", b}, {"mode", "custom"}, {"shape", "linear"}, {"outShape", "equalPower"}, {"length", 6000},
			{"outLength", 4000}});
	crossfaded(f.imported(later),
		{{"mode", "custom"}, {"shape", "linear"}, {"outShape", "equalPower"}, {"length", 6000}, {"outLength", 4000}});
	// Where the range cuts the overlap, and without Use Fade Curves, the one in front cuts the other.
	CHECK(f.exported(later, {{"range", {{"start", 0}, {"end", 44000}}}}) ==
		Json::parse("[[0, 0, 40000], [40000, 0, 4000]]"));
	CHECK(f.exported(later, {{"fades", false}}) == Json::parse("[[0, 0, 40000], [40000, 0, 24000]]"));

	// The earlier event in front: its fade out plays until a crossfade to the later one replaces it.
	const Json earlier = f.track();
	const Json d = f.event(earlier, clip, 40000, 0, 24000);
	const Json c = f.event(earlier, clip, 0, 0, 48000);
	setFades(c);
	setFades(d);
	CHECK(fades(f.imported(earlier).at(0)) == Json{2400, 1200});
	run(f.client, "crossfade.set", {{"from", c}, {"to", d}});
	crossfaded(f.imported(earlier), equalGain);
}

TEST_CASE("omfFile.import crossfades a dissolve and leaves clips that a transition can't join apart", "[integration]")
{
	// Two clips of a second that a transition overlaps by a quarter second, then one that ends with the second one's
	// start: nothing to crossfade.
	const bool dissolve = GENERATE(true, false);
	const test::TempDir dir;
	writeFile(dir.path() / "take.wav", 48000, 1);
	SimpleOmf omf;
	const uint32_t transition = omf.component("TRAN", 12000);
	const uint32_t definition = omf.add("EDEF");
	omf.text(definition, "OMFI:EDEF:EffectID",
		dissolve ? "omfi:effect:SimpleMonoAudioDissolve" : "omfi:effect:MonoAudioMixdown");
	const uint32_t effect = omf.component("EFFE", 12000);
	omf.reference(effect, "OMFI:EFFE:EffectKind", definition);
	omf.reference(transition, "OMFI:TRAN:Effect", effect);
	omf.composition({{"Tour", {omf.clip(0, 48000), transition, omf.clip(0, 48000), omf.clip(0, 6000)}}});
	omf.save(dir.path() / "mix.omf");
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json events = run(client, "omfFile.import", {{"file", utf8(dir.path() / "mix.omf")}}).at("events");
	REQUIRE(events.size() == 3);
	const Json project = run(client, "project.get");
	const Json second = byId(project.at("audioEvents"), events[1]);
	CHECK(second.at("position") == 36000);
	CHECK(second.at("crossfade").at("from") == events[0]);
	CHECK(second.at("crossfade").at("mode") == (dissolve ? "equalGain" : "equalPower"));
	CHECK(byId(project.at("audioEvents"), events[2]).at("position") == 84000);
	CHECK(byId(project.at("audioEvents"), events[2]).at("crossfade").is_null());
}

TEST_CASE("omfFile.import makes a dissolve from or to a filler a fade and keeps the fade out of a clip that no "
		  "crossfade joins",
	"[integration]")
{
	const test::TempDir dir;
	writeFile(dir.path() / "take.wav", 48000, 1);
	SimpleOmf omf;
	const auto transition = [&omf](int64_t length, const char* id)
	{
		const uint32_t definition = omf.add("EDEF");
		omf.text(definition, "OMFI:EDEF:EffectID", id);
		const uint32_t effect = omf.component("EFFE", length);
		omf.reference(effect, "OMFI:EFFE:EffectKind", definition);
		const uint32_t object = omf.component("TRAN", length);
		omf.reference(object, "OMFI:TRAN:Effect", effect);
		return object;
	};
	const char* const dissolve = "omfi:effect:SimpleMonoAudioDissolve";
	const char* const mixdown = "omfi:effect:MonoAudioMixdown";
	const auto fadedOut = [&omf]
	{
		const uint32_t object = omf.clip(0, 12000);
		omf.integer(object, "OMFI:SCLP:FadeOutLength", 1200);
		return object;
	};
	omf.composition({// A dissolve on both sides of a clip, none of which has to do with the clip before the filler.
		{"Dissolves",
			{fadedOut(), omf.component("FILL", 12000), transition(4800, dissolve), omf.clip(0, 24000),
				transition(2400, dissolve), omf.component("FILL", 12000)}},
		// A mixdown fades nothing itself.
		{"Mixdown", {omf.component("FILL", 12000), transition(4800, mixdown), omf.clip(0, 24000)}},
		// The later clip ends before the earlier one: no crossfade.
		{"Short", {fadedOut(), transition(4800, dissolve), omf.clip(0, 2400)}}});
	omf.save(dir.path() / "mix.omf");
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json result = run(client, "omfFile.import", {{"file", utf8(dir.path() / "mix.omf")}});
	const Json project = run(client, "project.get");
	Json found = Json::array();
	for (const Json& id : result.at("events"))
	{
		const Json event = byId(project.at("audioEvents"), id);
		CHECK(event.at("crossfade").is_null());
		CHECK(event.at("fadeIn").at("shape") == "linear");
		found.push_back({event.at("position"), event.at("length"), event.at("fadeIn").at("length"),
			event.at("fadeOut").at("length")});
	}
	CHECK(found ==
		Json::parse("[[0, 12000, 0, 1200], [19200, 24000, 4800, 2400], [7200, 24000, 0, 0], [0, 12000, 0, 1200], "
					"[7200, 2400, 0, 0]]"));
}

TEST_CASE("omfFile.export writes the events' volumes and names, and omfFile.import reads them back", "[integration]")
{
	OmfExport f;
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	const Json clip = f.clip("long.wav");
	const Json track = f.track();
	const Json flat = f.event(track, clip, 0, 0, 24000);
	const Json curved = f.event(track, clip, 24000, 12000, 48000);
	f.event(track, clip, 72000, 0, 9600);
	run(f.client, "audioEvent.set", {{"event", flat}, {"volume", -6.0}});
	run(f.client, "audioEvent.set", {{"event", curved}, {"volume", -3.0}});
	// Before the event's start, inside it with a jump, and after its end.
	run(f.client, "audioEvent.setVolumeCurve",
		{{"event", curved},
			{"points",
				{{{"position", 0}, {"volume", 0.0}}, {{"position", 24000}, {"volume", 0.0}},
					{{"position", 36000}, {"volume", -12.0}}, {{"position", 36000}, {"volume", 3.0}},
					{{"position", 96000}, {"volume", 3.0}}}}});
	const auto near = [](const Json& value, double expected)
	{ return std::abs(value.get<double>() - expected) < 0.01; };

	Json events = f.imported(track);
	REQUIRE(events.size() == 3);
	CHECK(near(events[0].at("volume"), -6.0));
	CHECK(events[0].at("name") == "long.wav"); // the pool clip's, not the media file's
	CHECK(events[2].at("volume") == 0.0);
	const Json curve = events[1].at("volumeCurve");
	const std::vector<std::pair<int64_t, double>> expected{
		{12000, -3.0}, {24000, -3.0}, {36000, -15.0}, {36000, 0.0}, {60000, 0.0}};
	REQUIRE(curve.size() == expected.size());
	for (size_t i = 0; i < expected.size(); ++i)
	{
		INFO("point " << i);
		CHECK(std::abs(curve[i].at("position").get<int64_t>() - expected[i].first) <= 1);
		CHECK(near(curve[i].at("volume"), expected[i].second));
	}
	// Without Export Clip-Based Volume and Export Clip Names.
	events = f.imported(track, {{"clipVolume", false}, {"clipNames", false}});
	CHECK(events[0].at("volume") == 0.0);
	CHECK(events[0].value("name", std::string()).empty());
	CHECK(events[1].value("volumeCurve", Json::array()).empty());

	// Import Clip Gain as Automation: the track's volume automation plays the gains, the events play at 0 dB.
	const std::string file = utf8(f.dir.path() / "gain.omf");
	run(f.client, "omfFile.export", {{"file", file}, {"embedMedia", false}});
	const Json result = run(f.reader, "omfFile.import", {{"file", file}, {"clipGainAsAutomation", true}});
	const Json project = run(f.reader, "project.get");
	CHECK(byId(project.at("audioEvents"), result.at("events")[0]).at("volume") == 0.0);
	Json lane;
	for (const Json& each : project.at("automation"))
		if (each.at("track") == result.at("tracks")[0])
			lane = each;
	REQUIRE(lane.is_object());
	CHECK(lane.at("target").at("type") == "volume");
	struct Point
	{
		int64_t position;
		double value;
		const char* shape;
	};
	const std::vector<Point> points{{0, -6.0, "step"}, {24000, -3.0, "linear"}, {36000, -3.0, "linear"},
		{48000, -15.0, "linear"}, {48000, 0.0, "linear"}, {72000, 0.0, "step"}, {72000, 0.0, "step"}};
	REQUIRE(lane.at("points").size() == points.size());
	for (size_t i = 0; i < points.size(); ++i)
	{
		INFO("point " << i);
		CHECK(std::abs(lane.at("points")[i].at("position").get<int64_t>() - points[i].position) <= 1);
		CHECK(near(lane.at("points")[i].at("value"), points[i].value));
		CHECK(lane.at("points")[i].at("shape") == points[i].shape);
	}
}

TEST_CASE(
	"omfFile.import follows a clip's gain up to the clip that crossfades in with clipGainAsAutomation", "[integration]")
{
	OmfExport f;
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	const Json clip = f.clip("long.wav");
	const Json track = f.track();
	const Json out = f.event(track, clip, 0, 0, 48000);
	const Json in = f.event(track, clip, 40000, 0, 24000);
	run(f.client, "crossfade.set", {{"from", out}, {"to", in}});
	run(f.client, "audioEvent.setVolumeCurve",
		{{"event", out}, {"points", {{{"position", 0}, {"volume", 0.0}}, {{"position", 48000}, {"volume", -20.0}}}}});
	const std::string file = utf8(f.dir.path() / "gain.omf");
	run(f.client, "omfFile.export", {{"file", file}, {"embedMedia", false}});
	run(f.reader, "omfFile.import", {{"file", file}, {"clipGainAsAutomation", true}});
	const Json lanes = run(f.reader, "project.get").at("automation");
	REQUIRE(lanes.size() == 1);
	const Json& points = lanes[0].at("points");
	REQUIRE(points.size() == 3);
	CHECK(points[0].at("position") == 0);
	CHECK(std::abs(points[0].at("value").get<double>()) < 0.01);
	CHECK(points[0].at("shape") == "linear");
	// The gain falls from 1 to 0.1 over 48000 samples: 0.25 after 40000.
	CHECK(points[1].at("position") == 40000);
	CHECK(std::abs(points[1].at("value").get<double>() - (20.0 * std::log10(0.25))) < 0.01);
	CHECK(points[1].at("shape") == "step");
	CHECK(points[2].at("position") == 40000);
	CHECK(points[2].at("value") == 0.0);
}

TEST_CASE("omfFile.export consolidates events with handles and converts the sample size", "[integration]")
{
	const bool embed = GENERATE(false, true);
	OmfExport f;
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	const Json clip = f.clip("long.wav");
	const Json track = f.track();
	f.event(track, clip, 0, 48000, 24000);
	f.event(track, clip, 24000, 1000, 4000);
	const fs::path file = f.dir.path() / "out" / "mix.omf";
	fs::create_directories(file.parent_path());
	const auto exported = [&](Json options)
	{
		options.update({{"file", utf8(file)}, {"embedMedia", embed}});
		run(f.client, "omfFile.export", options);
		const Json result = run(f.reader, "omfFile.import", {{"file", utf8(file)}});
		const Json project = run(f.reader, "project.get");
		Json events = Json::array();
		for (const Json& id : result.at("events"))
		{
			Json event = byId(project.at("audioEvents"), id);
			const Json used = byId(project.at("clips"), event.at("clip"));
			event["media"] = byId(project.at("media"), used.at("media"));
			events.push_back(event);
		}
		return events;
	};
	const auto samples = [](const Json& event)
	{
		const auto reader = AudioFileReader::open(event.at("media").at("path").get<std::string>());
		std::vector<float> all(static_cast<size_t>(reader->info().frames));
		reader->read(all.data(), all.size());
		return all;
	};
	const std::vector<float> source = [&]
	{
		const auto reader = AudioFileReader::open(utf8(f.dir.path() / "long.wav"));
		std::vector<float> all(96000);
		reader->read(all.data(), all.size());
		return all;
	}();

	// 100 ms of handles, as far as the file goes, each portion in a file of its own.
	Json events = exported({{"consolidate", true}, {"handleLength", 100}});
	REQUIRE(events.size() == 2);
	CHECK(events[0].at("offset") == 4800);
	CHECK(events[0].at("length") == 24000);
	CHECK(events[0].at("media").at("length") == 24000 + 9600);
	CHECK(events[1].at("offset") == 1000);
	CHECK(events[1].at("media").at("length") == 1000 + 4000 + 4800);
	const std::vector<float> portion = samples(events[0]);
	CHECK(std::equal(portion.begin(), portion.end(), source.begin() + 48000 - 4800));
	// Referenced, the portions are in the media folder next to the file, even without Copy Media.
	CHECK(fs::exists(f.dir.path() / "out" / "mix Media" / "long.wav") == !embed);

	// Another sample size; media files that have it stay as they are.
	events = exported({{"sampleSize", 16}});
	REQUIRE(events.size() == 2);
	CHECK(events[0].at("media").at("id") == events[1].at("media").at("id"));
	const std::string converted = events[0].at("media").at("path").get<std::string>();
	CHECK(AudioFileReader::open(converted)->info().sampleFormat == SampleFormat::Int16);
	CHECK(AudioFileReader::open(converted)->info().frames == 96000);

	// A file that has the sample size, but has to be converted to be embedded, keeps it.
	writeFile(f.dir.path() / "hat.flac", 4800, 1, 48000.0, AudioFormat::Flac, SampleFormat::Int16);
	const Json hats = f.track();
	f.event(hats, f.clip("hat.flac"), 0, 0, 4800);
	events = exported({{"sampleSize", 16}, {"tracks", {hats}}});
	REQUIRE(events.size() == 1);
	const std::string hat = events[0].at("media").at("path").get<std::string>();
	CHECK(AudioFileReader::open(hat)->info().sampleFormat == SampleFormat::Int16);
	CHECK(samples(events[0]) == readAll(utf8(f.dir.path() / "hat.flac")));
}

TEST_CASE("omfFile.export and omfFile.import know OMF 1.0 files", "[integration]")
{
	const bool embed = GENERATE(false, true);
	OmfExport f;
	run(f.client, "project.set", {{"startTime", 3600.0}});
	run(f.reader, "project.set", {{"startTime", 3590.0}});
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	writeFile(f.dir.path() / "snare.wav", 44100, 2, 44100.0);
	const Json track = f.track();
	run(f.client, "track.set", {{"track", track}, {"name", "Tour"}});
	const Json faded = f.event(track, f.clip("long.wav"), 4800, 1000, 48000);
	f.event(track, f.clip("snare.wav"), 60000, 22050, 22050);
	run(f.client, "audioEvent.setFades", {{"event", faded}, {"fadeIn", {{"length", 4800}, {"shape", "linear"}}}});
	const std::string file = utf8(f.dir.path() / "old.omf");
	CHECK(run(f.client, "omfFile.export", {{"file", file}, {"version", 1}, {"embedMedia", embed}}) ==
		Json{{"tracks", 1}, {"events", 2}});
	const std::vector<uint8_t> bytes = fileBytes(f.dir.path() / "old.omf");
	CHECK(bytes.at(bytes.size() - 12) == 1);
	CHECK(run(f.reader, "omfFile.tracks", {{"file", file}}).at("tracks") ==
		Json::parse(R"([{"name": "Tour", "type": "audio", "clips": 2}])"));
	const Json result = run(f.reader, "omfFile.import", {{"file", file}, {"placement", "timecode"}});
	REQUIRE(result.at("events").size() == 2);
	REQUIRE(result.at("media").size() == 2);
	const Json project = run(f.reader, "project.get");
	const Json first = byId(project.at("audioEvents"), result.at("events")[0]);
	const Json second = byId(project.at("audioEvents"), result.at("events")[1]);
	CHECK(first.at("position") == 480000 + 4800);
	CHECK(first.at("offset") == 1000);
	CHECK(first.at("length") == 48000);
	CHECK(first.at("fadeIn").at("length") == 0); // OMF 1.0 has none
	CHECK(second.at("position") == 480000 + 60000);
	CHECK(second.at("offset") == 22050);
	CHECK(second.at("length") == 22050);
}

TEST_CASE(
	"omfFile.import places clips at the file's timecode, extends the project and marks video clips", "[integration]")
{
	// A file at 30 frames per second whose timecode starts at 01:00:00:15, with a clip after 1.5 seconds.
	const test::TempDir dir;
	writeFile(dir.path() / "take.wav", 48000, 1);
	SimpleOmf omf;
	const uint32_t start = omf.component("TCCP", 300, omf.timecode);
	omf.integer(start, "OMFI:TCCP:Start", (3600 * 30) + 15);
	omf.integer(start, "OMFI:TCCP:FPS", 30, "omfi:UInt16", 2);
	const uint32_t shot = omf.component("SCLP", 48000, omf.picture);
	omf.uid(shot, "OMFI:SCLP:SourceID", 77); // a mob that isn't in the file
	omf.composition({{"Tour", {omf.component("FILL", 72000), omf.clip(0, 24000)}},
						{"V1", {omf.component("FILL", 24000, omf.picture), shot}}},
		{{30, start}});
	omf.save(dir.path() / "mix.omf");
	const std::string file = utf8(dir.path() / "mix.omf");
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "project.set", {{"frameRate", "25"}, {"startTime", 3000.0}, {"length", 60.0}});
	CHECK(run(client, "omfFile.tracks", {{"file", file}}).at("tracks") ==
		Json::parse(R"([{"name": "Tour", "type": "audio", "clips": 1}, {"name": "V1", "type": "video", "clips": 1}])"));
	const auto import = [&](Json parameters)
	{
		parameters["file"] = file;
		return run(client, "omfFile.import", parameters);
	};
	const auto position = [&](const Json& result)
	{
		return byId(run(client, "project.get").at("audioEvents"), result.at("events")[0]).at("position").get<int64_t>();
	};

	CHECK(position(import({{"position", 100}})) == 100 + 72000);
	CHECK(run(client, "project.get").at("length") == 60.0);
	// At the timecode position: 01:00:02:00. Its start's 15 frames of 30 are half a second at any frame rate, 12.5
	// frames of 25, as are the others.
	CHECK(position(import({{"placement", "timecode"}})) == 602 * 48000);
	CHECK(run(client, "project.get").at("length") == 602.5);
	CHECK(position(import({{"placement", "absolute"}})) == 602 * 48000);
	// At a pulled-down rate a second of timecode takes 1.001 seconds, but the distances in the file stay with absolute.
	run(client, "project.set", {{"frameRate", "29.97"}});
	CHECK(position(import({{"placement", "timecode"}})) == std::llround(((3602 * 1.001) - 3000.0) * 48000.0));
	CHECK(position(import({{"placement", "absolute"}})) == std::llround(((3600.5 * 1.001) + 1.5 - 3000.0) * 48000.0));

	// Markers where the video clips start.
	const Json marked = import({{"position", 0}, {"videoMarkers", true}, {"tracks", Json::array()}});
	REQUIRE(marked.at("markers").size() == 1);
	const Json marker = byId(run(client, "project.get").at("markers"), marked.at("markers")[0]);
	CHECK(marker.at("position") == 24000);
	CHECK(marker.at("name") == "V1");

	run(client, "project.set", {{"startTime", 4000.0}});
	CHECK_THAT(reject(client, "omfFile.import", {{"file", file}, {"placement", "timecode"}}),
		ContainsSubstring("before the project's start"));
	CHECK_THAT(reject(client, "omfFile.import", {{"file", file}, {"placement", "absolute"}, {"position", 0}}),
		ContainsSubstring("position"));
}

TEST_CASE("omfFile.import and omfFile.export count drop-frame timecode", "[integration]")
{
	OmfExport f;
	writeFile(f.dir.path() / "take.wav", 48000, 1);
	// At 25 frames per second from 01:00:59:24, with a clip there, at 01:01:00:00 and at 01:01:00:02.
	SimpleOmf omf;
	const uint32_t start = omf.component("TCCP", 250, omf.timecode);
	omf.integer(start, "OMFI:TCCP:Start", (3659 * 25) + 24);
	omf.integer(start, "OMFI:TCCP:FPS", 25, "omfi:UInt16", 2);
	omf.composition({{"Tour", {omf.clip(0, 1920), omf.clip(0, 3840), omf.clip(0, 1920)}}}, {{25, start}});
	omf.save(f.dir.path() / "mix.omf");
	run(f.reader, "project.set", {{"frameRate", "29.97dfps"}, {"startTime", 3000.0}});
	const Json result =
		run(f.reader, "omfFile.import", {{"file", utf8(f.dir.path() / "mix.omf")}, {"placement", "timecode"}});
	const Json project = run(f.reader, "project.get");
	// 01:00:59;28.8, the minute's first label 01:01:00;02 as ;00 and ;01 don't exist, and 01:01:00;02.4.
	const std::vector<double> frames{109690.8, 109692.0, 109692.4};
	REQUIRE(result.at("events").size() == frames.size());
	for (size_t i = 0; i < frames.size(); ++i)
	{
		INFO("event " << i);
		CHECK(byId(project.at("audioEvents"), result.at("events")[i]).at("position") ==
			std::llround(((frames[i] * 1.001 / 30.0) - 3000.0) * 48000.0));
	}

	// The export counts frames, not labels: 01:01:00;02 is frame 109692.
	run(f.client, "project.set", {{"frameRate", "29.97dfps"}, {"startTime", 109692.0 * 1.001 / 30.0}});
	const Json track = f.track();
	f.event(track, f.clip("take.wav"), 0, 0, 48000);
	run(f.client, "omfFile.export", {{"file", utf8(f.dir.path() / "drop.omf")}});
	const gnubase::engine::omf::File written = gnubase::engine::omf::read(f.dir.path() / "drop.omf");
	REQUIRE(written.tracks.size() == 1);
	const auto timecode = written.tracks[0].start.value_or(gnubase::engine::omf::StartTimecode{});
	CHECK(timecode.frame == 109692);
	CHECK(timecode.fps == 30);
	CHECK(timecode.drop);
	CHECK(timecode.pullDown);
}

TEST_CASE("omfFile.export and omfFile.import keep the fades of media at another sample rate", "[integration]")
{
	// The fades count in clip frames, 96 kHz here; the OMF file's in the exporting project's 48 kHz, and the
	// importing project runs at 44.1 kHz.
	OmfExport f;
	writeFile(f.dir.path() / "fast.wav", 96000, 1, 96000.0);
	const Json track = f.track();
	const Json event = f.event(track, f.clip("fast.wav"), 0, 0, 96000);
	run(f.client, "audioEvent.setFades",
		{{"event", event}, {"fadeIn", {{"length", 9600}, {"shape", "linear"}}},
			{"fadeOut", {{"length", 4800}, {"shape", "equalPower"}}}});
	run(f.reader, "project.set", {{"sampleRate", 44100.0}});
	const Json events = f.imported(track);
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("length") == 96000);
	CHECK(events[0].at("fadeIn") == Json{{"length", 9600}, {"shape", "linear"}});
	CHECK(events[0].at("fadeOut") == Json{{"length", 4800}, {"shape", "equalPower"}});
}

TEST_CASE("omfFile.export moves clips to frames with quantizeToFrames", "[integration]")
{
	OmfExport f;
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	const Json clip = f.clip("long.wav");
	const Json track = f.track();
	f.event(track, clip, 0, 0, 2000);
	const Json cut = f.event(track, clip, 2000, 0, 1000);
	f.event(track, clip, 5000, 0, 1000);
	run(f.client, "audioEvent.setFades", {{"event", cut}, {"fadeOut", {{"length", 500}, {"shape", "linear"}}}});
	CHECK(f.exported(track) == Json::parse("[[0, 0, 2000], [2000, 0, 1000], [5000, 0, 1000]]"));
	// At 25 frames per second a frame is 1920 sample frames: 5000 moves to 5760. 2000 would move to 1920, into the
	// clip before, so its start is cut off up to where that clip ends.
	CHECK(f.exported(track, {{"quantizeToFrames", true}}) ==
		Json::parse("[[0, 0, 2000], [2000, 80, 920], [5760, 0, 1000]]"));
	// The cut start loses nothing but its own fade: the fade out stays.
	CHECK(f.imported(track, {{"quantizeToFrames", true}}).at(1).at("fadeOut").at("length") == 500);
	run(f.client, "project.set", {{"frameRate", "50"}});
	CHECK(f.exported(track, {{"quantizeToFrames", true}}) ==
		Json::parse("[[0, 0, 2000], [2000, 80, 920], [4800, 0, 1000]]"));
}

TEST_CASE("omfFile.export fades a crossfade over the overlap that quantizeToFrames leaves", "[integration]")
{
	OmfExport f;
	writeFile(f.dir.path() / "long.wav", 96000, 1);
	const Json clip = f.clip("long.wav");
	// At 25 frames per second a frame is 1920 sample frames.
	const auto quantized = [&](int64_t end, int64_t start, const Json& lengths)
	{
		const Json track = f.track();
		const Json out = f.event(track, clip, 0, 0, end);
		const Json in = f.event(track, clip, start, 0, 24000);
		Json crossfade = {{"from", out}, {"to", in}, {"mode", "equalGain"}, {"shape", "linear"}};
		crossfade.update(lengths);
		run(f.client, "crossfade.set", crossfade);
		return f.imported(track, {{"quantizeToFrames", true}});
	};

	// 47000 moves to 46080: the overlap grows from 2000 to 2920, and with it both fades, also those of a set length.
	for (const auto& [length, expected] : std::vector<std::pair<int, int>>{{0, 2920}, {2000, 2920}, {1000, 1460}})
	{
		INFO("length " << length);
		const Json events = quantized(49000, 47000, {{"length", length}, {"outLength", length}});
		REQUIRE(events.size() == 2);
		CHECK(events[1].at("position") == 46080);
		REQUIRE(events[1].at("crossfade").is_object());
		CHECK(events[1].at("crossfade").at("length") == expected);
		CHECK(events[1].at("crossfade").at("outLength") == expected);
	}

	// 47100 moves to 48000, where the clip before ends: neither a transition nor fades.
	for (const int length : {0, 500})
	{
		INFO("length " << length);
		const Json events = quantized(48000, 47100, {{"length", length}, {"outLength", length}});
		REQUIRE(events.size() == 2);
		CHECK(events[1].at("position") == 48000);
		CHECK(events[1].at("crossfade").is_null());
		CHECK(events[0].at("fadeOut").at("length") == 0);
		CHECK(events[1].at("fadeIn").at("length") == 0);
	}
}

TEST_CASE("omfFile.export copies the media it refers to with copyMedia", "[integration]")
{
	OmfExport f;
	fs::create_directories(f.dir.path() / "a");
	fs::create_directories(f.dir.path() / "b");
	writeFile(f.dir.path() / "a" / "kick.wav", 4800, 1);
	writeFile(f.dir.path() / "b" / "kick.wav", 9600, 1);
	const Json track = f.track();
	f.event(track, f.clip("a/kick.wav"), 0, 0, 4800);
	f.event(track, f.clip("b/kick.wav"), 4800, 0, 9600);
	fs::create_directories(f.dir.path() / "out");
	const fs::path file = f.dir.path() / "out" / "mix.omf";

	// By default into a folder next to the OMF file, named after it, each media file once under a free name.
	run(f.client, "omfFile.export", {{"file", utf8(file)}, {"embedMedia", false}, {"copyMedia", true}});
	const fs::path copies = f.dir.path() / "out" / "mix Media";
	CHECK(fileBytes(copies / "kick.wav") == fileBytes(f.dir.path() / "a" / "kick.wav"));
	CHECK(fileBytes(copies / "kick-2.wav") == fileBytes(f.dir.path() / "b" / "kick.wav"));
	// The OMF file and its media folder travel together: the import finds the copies in the folder next to it. (Moved
	// before an engine opens the copies, which Windows wouldn't let go.)
	fs::create_directories(f.dir.path() / "travel");
	run(f.client, "omfFile.export",
		{{"file", utf8(f.dir.path() / "travel" / "mix.omf")}, {"embedMedia", false}, {"copyMedia", true}});
	fs::rename(f.dir.path() / "travel", f.dir.path() / "moved");
	const fs::path moved = f.dir.path() / "moved" / "mix Media";
	const Json found = run(f.reader, "omfFile.import", {{"file", utf8(f.dir.path() / "moved" / "mix.omf")}});
	const Json after = run(f.reader, "project.get");
	CHECK(byId(after.at("media"), found.at("media")[0]).at("path") == utf8(moved / "kick.wav"));
	CHECK(byId(after.at("media"), found.at("media")[1]).at("path") == utf8(moved / "kick-2.wav"));

	// The OMF file refers to the copies.
	fs::remove_all(f.dir.path() / "a");
	fs::remove_all(f.dir.path() / "b");
	const Json result = run(f.reader, "omfFile.import", {{"file", utf8(file)}});
	const Json project = run(f.reader, "project.get");
	CHECK(byId(project.at("media"), result.at("media")[0]).at("path") == utf8(copies / "kick.wav"));
	CHECK(byId(project.at("media"), result.at("media")[1]).at("path") == utf8(copies / "kick-2.wav"));

	// Or into mediaFolder, which is created; media the OMF file contains aren't copied.
	writeFile(f.dir.path() / "snare.wav", 4800, 1);
	const Json snare = f.track();
	f.event(snare, f.clip("snare.wav"), 0, 0, 4800);
	const fs::path chosen = f.dir.path() / "chosen" / "media";
	run(f.client, "omfFile.export",
		{{"file", utf8(file)}, {"tracks", {snare}}, {"embedMedia", false}, {"copyMedia", true},
			{"mediaFolder", utf8(chosen)}});
	CHECK(fs::exists(chosen / "snare.wav"));
	const fs::path embedded = f.dir.path() / "embedded";
	run(f.client, "omfFile.export",
		{{"file", utf8(file)}, {"tracks", {snare}}, {"copyMedia", true}, {"mediaFolder", utf8(embedded)}});
	CHECK(!fs::exists(embedded));
}

TEST_CASE("omfFile.export embeds Wave64, Ogg Vorbis and MP3 media as WAV", "[integration]")
{
	OmfExport f;
	writeWave64(f.dir.path() / "take.w64", 4800);
	fs::copy_file(dataFile("sine440.ogg"), f.dir.path() / "sine.ogg");
	fs::copy_file(dataFile("sine440.mp3"), f.dir.path() / "sine.mp3");
	const std::vector<const char*> names{"take.w64", "sine.ogg", "sine.mp3"};
	struct Original
	{
		std::vector<float> samples;
		double sampleRate = 0.0;
		int channels = 0;
	};
	std::vector<Original> originals;
	for (const char* name : names)
	{
		const auto reader = AudioFileReader::open(utf8(f.dir.path() / name));
		originals.push_back({readAll(utf8(f.dir.path() / name)), reader->info().sampleRate, reader->info().channels});
	}
	const Json track = f.track();
	int64_t position = 0;
	for (const char* name : names)
	{
		const Json media = run(f.client, "media.add", {{"path", utf8(f.dir.path() / name)}}).at("media");
		const Json clip = run(f.client, "clip.add", {{"media", media.at("id")}, {"name", name}}).at("clip").at("id");
		const auto length = media.at("length").get<int64_t>();
		f.event(track, clip, position, 0, length);
		position += length;
	}
	const fs::path file = f.dir.path() / "out.omf";
	run(f.client, "omfFile.export", {{"file", utf8(file)}, {"tracks", {track}}});
	// The temporary WAV files the export converted the media into are removed again.
	for (const fs::directory_entry& entry : fs::directory_iterator(f.dir.path()))
		CHECK(entry.path().extension() != ".wav");

	// A failed export removes what it converted meanwhile: the Wave64 clip comes first, the missing file second.
	writeFile(f.dir.path() / "lost.wav", 480, 1);
	const Json lost = f.clip("lost.wav");
	fs::remove(f.dir.path() / "lost.wav");
	const Json failing = f.track();
	f.event(failing, f.clip("take.w64"), 0, 0, 4800);
	f.event(failing, lost, 4800, 0, 480);
	const fs::path failed = f.dir.path() / "failed.omf";
	CHECK_THAT(
		reject(f.client, "omfFile.export", {{"file", utf8(failed)}, {"tracks", {failing}}}), ContainsSubstring("lost"));
	CHECK(!fs::exists(failed));
	for (const fs::directory_entry& entry : fs::directory_iterator(f.dir.path()))
		CHECK(entry.path().extension() != ".wav");

	for (const char* name : names)
		fs::remove(f.dir.path() / name);
	const Json result = run(f.reader, "omfFile.import", {{"file", utf8(file)}});
	const Json project = run(f.reader, "project.get");
	REQUIRE(result.at("media").size() == names.size());
	for (size_t i = 0; i < names.size(); ++i)
	{
		INFO(names[i]);
		const Json imported = byId(project.at("media"), result.at("media")[i]);
		const fs::path path = fs::u8path(imported.at("path").get<std::string>());
		CHECK(path.parent_path() == f.dir.path() / "importing" / "Recordings");
		CHECK(path.extension() == ".wav");
		CHECK(imported.at("sampleRate") == originals[i].sampleRate);
		CHECK(imported.at("channels") == originals[i].channels);
		CHECK(readAll(utf8(path)) == originals[i].samples);
	}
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
		bool ejected = false;
		std::vector<int> speeds;

		static int16_t sampleAt(int64_t frame, int channel)
		{
			return static_cast<int16_t>((((frame * 7) + (int64_t{channel} * 1000)) % 65536) - 32768);
		}

		std::string id() const override { return "fake"; }

		std::vector<cd::Track> tracks() override { return {{1, 0, 10, "First: Song"}, {2, 10, 30, ""}}; }

		void eject() override { ejected = true; }

		void setSpeed(int speed) override { speeds.push_back(speed); }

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

TEST_CASE("CD-Text packs give the tracks' titles", "[unit]")
{
	// Titles run on from one pack into the next, a tab repeats the one before, and performers (0x81) and a second
	// language's titles don't count.
	std::vector<uint8_t> packs;
	const auto pack = [&packs](uint8_t kind, uint8_t track, uint8_t place, const std::string& text)
	{
		packs.insert(packs.end(), {kind, track, static_cast<uint8_t>(packs.size() / 18), place});
		for (size_t i = 0; i < 12; ++i)
			packs.push_back(i < text.size() ? static_cast<uint8_t>(text[i]) : uint8_t{0});
		packs.insert(packs.end(), {0, 0}); // the checksum, which isn't read
	};
	pack(0x80, 0, 0, std::string("Album\0First ", 12));
	pack(0x80, 1, 6,
		std::string("Song\0\xDC"
					"ber\0\t\0",
			12));
	pack(0x81, 0, 0, "Somebody");
	pack(0x80, 0, 0x10, "Another");
	const std::map<int, std::string> titles = cd::cdTextTitles(packs.data(), packs.size());
	CHECK(titles ==
		std::map<int, std::string>{{0, "Album"}, {1, "First Song"},
			{2,
				"\xC3\x9C"
				"ber"},
			{3,
				"\xC3\x9C"
				"ber"}});
	CHECK(cd::cdTextTitles(packs.data(), 17).empty()); // cut off
	packs[3] |= 0x80;                                  // two-byte characters
	CHECK(cd::cdTextTitles(packs.data(), packs.size()).empty());
}

TEST_CASE("audition.start plays a section of a CD track", "[integration]")
{
	Engine engine;
	Client client(engine);
	const auto drive = insertFakeDrive(engine);
	run(client, "project.set", {{"sampleRate", 44100}});
	run(client, "audio.setDevice",
		{{"sampleRate", 44100}, {"blockSize", 100}, {"inputChannels", 0}, {"captureSeconds", 1}});
	const auto playing = [](int track)
	{
		return Json{
			{"track", 0}, {"media", 0}, {"clip", 0}, {"mode", "play"}, {"cd", {{"drive", "fake"}, {"track", track}}}};
	};
	// From inside a sector, over the sectors of several reads.
	CHECK(run(client, "audition.start",
			  {{"cd", {{"drive", "fake"}, {"track", 2}}}, {"position", 1000}, {"end", 13000}}) == playing(2));
	run(client, "audio.render", {{"frames", 14000}});
	CHECK(run(client, "audition.stop").at("mode") == "off");
	for (const int channel : {0, 1})
	{
		const auto output = run(client, "audio.capture", {{"channel", channel}, {"start", 0}, {"frames", 14000}})
								.at("samples")
								.get<std::vector<float>>();
		size_t wrong = 0;
		for (int64_t i = 0; i < 14000; ++i)
		{
			const float expected =
				i < 12000 ? static_cast<float>(FakeDrive::sampleAt(5880 + 1000 + i, channel)) / 32768.0f : 0.0f;
			if (output[static_cast<size_t>(i)] != expected)
				++wrong;
		}
		CHECK(wrong == 0);
	}
	const auto refused = [&client](int track, int64_t position)
	{
		return reject(
			client, "audition.start", {{"cd", {{"drive", "fake"}, {"track", track}}}, {"position", position}});
	};
	CHECK_THAT(refused(3, 0), ContainsSubstring("no audio track 3"));
	CHECK_THAT(refused(1, 5880), ContainsSubstring("position must be 0 to 5879"));
	// A track that can't be read plays as silence.
	drive->failing = true;
	CHECK(run(client, "audition.start", {{"cd", {{"drive", "fake"}, {"track", 1}}}, {"position", 0}}) == playing(1));
	run(client, "audio.render", {{"frames", 100}});
	run(client, "audition.stop");
}

TEST_CASE("audition.start plays a section of a CD track at the project's sample rate", "[integration]")
{
	Engine engine;
	Client client(engine);
	insertFakeDrive(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 100}, {"inputChannels", 0}, {"captureSeconds", 1}});
	run(client, "project.set", {{"sampleRate", 48000}});
	// position and end are frames of the CD: 14700 of them last 16000 at 48 kHz, from frame 1600 on.
	run(client, "audition.start",
		{{"cd", {{"drive", "fake"}, {"track", 2}}}, {"position", 1470}, {"end", 1470 + 14700}});
	run(client, "audio.render", {{"frames", 17000}});
	CHECK(run(client, "audition.stop").at("mode") == "off");
	for (const int channel : {0, 1})
	{
		const auto output = run(client, "audio.capture", {{"channel", channel}, {"start", 0}, {"frames", 17000}})
								.at("samples")
								.get<std::vector<float>>();
		size_t wrong = 0;
		for (int64_t i = 0; i < 17000; ++i)
		{
			// The fake CD's samples rise by 7 a frame until they wrap, so the frames between them lie on the line. The
			// resampler rings where they wrap and next to the ends.
			const double frame = 5880.0 + (static_cast<double>(1600 + i) * 44100.0 / 48000.0);
			const double place = std::fmod((frame * 7.0) + (channel * 1000.0), 65536.0);
			if (i < 16000 && (place < 2000.0 || place > 63536.0))
				continue;
			const auto expected = i < 16000 ? static_cast<float>((place - 32768.0) / 32768.0) : 0.0f;
			if (std::abs(output[static_cast<size_t>(i)] - expected) > 0.002f)
				++wrong;
		}
		CHECK(wrong == 0);
	}
}

TEST_CASE("audioCd.eject opens the drive, and audioCd.import can only copy, at a speed", "[integration]")
{
	SavedProject song;
	const auto drive = insertFakeDrive(song.engine);
	const Json before = run(song.client, "project.get");
	const Json job = importCd(song.client,
		{{"tracks", {{{"number", 2}, {"name", "Copy"}}}}, {"copyOnly", true}, {"speed", 8},
			{"folder", utf8(song.library)}});
	REQUIRE(job.at("state") == "done");
	CHECK(job.at("result") == Json{{"files", {utf8(song.library / "Copy.wav")}}});
	CHECK(holdsCd(song.library / "Copy.wav", 5880, 17640));
	CHECK(drive->speeds == std::vector<int>{8, 0}); // as fast as it can again once it is done
	CHECK(run(song.client, "project.get") == before);

	CHECK(!drive->ejected);
	run(song.client, "audioCd.eject", {{"drive", "fake"}});
	CHECK(drive->ejected);
	CHECK_THAT(reject(song.client, "audioCd.eject", {{"drive", "E:"}}), ContainsSubstring("no CD drive E:"));

	// Also when the job is cancelled or fails.
	drive->speeds.clear();
	const Json copy = {{"drive", "fake"}, {"tracks", {{{"number", 2}}}}, {"copyOnly", true}, {"speed", 4}};
	const Json cancelled = test::whileHeld(song.engine, song.client, "audioCd.import", copy,
		[&song](uint64_t id) { run(song.client, "job.cancel", {{"job", id}}); });
	CHECK(cancelled.at("state") == "cancelled");
	CHECK(drive->speeds == std::vector<int>{4, 0});
	drive->speeds.clear();
	drive->failing = true;
	CHECK(importCd(song.client, copy).at("state") == "failed");
	CHECK(drive->speeds == std::vector<int>{4, 0});
}

TEST_CASE("audioCd.import copies CD tracks into WAV files and imports them onto new tracks", "[integration]")
{
	SavedProject song;
	insertFakeDrive(song.engine);
	const Json drives = run(song.client, "audioCd.drives");
	CHECK(drives.at("drives") == Json::parse(R"([{"id": "fake"}])"));
	CHECK(drives.at("folder") == utf8(song.media));
	CHECK(run(song.client, "audioCd.tracks", {{"drive", "fake"}}).at("tracks") ==
		Json::parse(R"([{"number": 1, "length": 5880, "name": "First_ Song"},
			{"number": 2, "length": 17640, "name": ""}])"));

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
	const fs::path file = dir.path() / "settings" / "Recordings" / "First_ Song.wav"; // its CD-Text title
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
