// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audiofile/audiofile.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
namespace test = gnubase::test;
namespace fs = std::filesystem;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::readZip;
using gnubase::test::waitForJob;
using gnubase::test::whileHeld;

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

	ObjectId idOf(const Json& value, const char* key)
	{
		return value.at(key).at("id").get<ObjectId>();
	}

	std::string utf8(const fs::path& path)
	{
		return path.u8string();
	}

	// Noise, so that every frame differs and a misplaced range shows.
	void writeNoise(const fs::path& path, int64_t frames, const WriteOptions& options, unsigned seed)
	{
		fs::create_directories(path.parent_path());
		const int channels = options.channels;
		const auto writer = AudioFileWriter::create(utf8(path), options);
		std::mt19937 random(seed);
		std::uniform_real_distribution<float> sample(-0.5f, 0.5f);
		std::vector<float> samples(static_cast<size_t>(frames) * static_cast<size_t>(channels));
		for (float& value : samples)
			value = sample(random);
		writer->write(samples.data(), static_cast<size_t>(frames));
		writer->close();
	}

	// 48 kHz noise, Int24 by default, as most recordings.
	void writeNoise(const fs::path& path, int64_t frames, int channels = 2, unsigned seed = 1,
		SampleFormat format = SampleFormat::Int24)
	{
		WriteOptions options;
		options.sampleFormat = format;
		options.sampleRate = 48000.0;
		options.channels = channels;
		writeNoise(path, frames, options, seed);
	}

	std::string bytesOf(const fs::path& path)
	{
		std::ifstream file(path, std::ios::binary);
		return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	}

	// Compared here, so that a failure doesn't print binary files.
	bool sameFiles(const fs::path& a, const fs::path& b)
	{
		return bytesOf(a) == bytesOf(b);
	}

	// Frames [start, start + frames) of a file as the engine reads it.
	test::Audio readFrames(const std::string& path, int64_t start, int64_t frames)
	{
		const auto reader = AudioFileReader::open(path);
		test::Audio audio;
		audio.channels = reader->info().channels;
		audio.sampleRate = static_cast<int>(reader->info().sampleRate);
		audio.samples.resize(static_cast<size_t>(frames) * static_cast<size_t>(audio.channels));
		reader->seek(start);
		const size_t read = reader->read(audio.samples.data(), static_cast<size_t>(frames));
		audio.samples.resize(read * static_cast<size_t>(audio.channels));
		return audio;
	}

	int64_t framesOf(const std::string& path)
	{
		return AudioFileReader::open(path)->info().frames;
	}

	// Runs a command that starts a job and waits for the job; requires it to succeed and returns its result.
	Json runJob(Client& client, const std::string& command, Json parameters)
	{
		const uint64_t job = run(client, command, std::move(parameters)).at("job").at("id").get<uint64_t>();
		const Json finished = waitForJob(client, job);
		INFO(finished.dump());
		REQUIRE(finished.at("state") == "done");
		CHECK(run(client, "job.get", {{"job", job}}).at("job") == finished);
		return finished.at("result");
	}

	// Starts a backup and waits for it; requires it to succeed and returns its result.
	Json backup(Client& client, Json parameters)
	{
		return runJob(client, "project.backup", std::move(parameters));
	}

	// Plays the first frames of the project through the dummy device and returns both output channels.
	std::vector<std::vector<float>> render(Client& client, int64_t frames)
	{
		run(client, "audio.setDevice", {{"blockSize", 256}, {"inputChannels", 0}, {"captureSeconds", 12}});
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", frames}});
		run(client, "transport.stop");
		std::vector<std::vector<float>> channels;
		channels.reserve(2);
		for (int channel = 0; channel < 2; ++channel)
			channels.push_back(run(client, "audio.capture", {{"channel", channel}, {"start", 0}, {"frames", frames}})
					.at("samples")
					.get<std::vector<float>>());
		return channels;
	}

	bool inside(const std::string& file, const fs::path& folder)
	{
		const fs::path relative = fs::u8path(file).lexically_normal().lexically_relative(folder.lexically_normal());
		return !relative.empty() && *relative.begin() != fs::path("..");
	}

	std::set<std::string> filesIn(const fs::path& folder)
	{
		std::set<std::string> names;
		if (fs::exists(folder))
			for (const fs::directory_entry& entry : fs::recursive_directory_iterator(folder))
				if (entry.is_regular_file())
					names.insert(entry.path().lexically_relative(folder).generic_u8string());
		return names;
	}

	struct Song
	{
		Engine engine;
		Client client{engine};
		ObjectId track = 0;

		Song() { track = idOf(run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}), "track"); }

		ObjectId addMedia(const fs::path& file)
		{
			return idOf(run(client, "media.add", {{"path", utf8(file)}}), "media");
		}

		ObjectId addClip(ObjectId media) { return idOf(run(client, "clip.add", {{"media", media}}), "clip"); }

		void addEvent(ObjectId clip, int64_t position, int64_t offset, int64_t length)
		{
			run(client, "audioEvent.add",
				{{"track", track}, {"clip", clip}, {"position", position}, {"offset", offset}, {"length", length}});
		}
	};
}

TEST_CASE("a backup opens on a clean machine", "[integration]")
{
	const test::TempDir dir;
	const fs::path elsewhere = dir.path() / "library";
	writeNoise(elsewhere / "drums.wav", 48000, 2, 1);
	writeNoise(elsewhere / "sub" / "bass.wav", 24000, 1, 2);
	writeNoise(elsewhere / "other" / "drums.wav", 12000, 2, 3); // the same name as the first one

	auto owner = std::make_unique<Song>(); // closed before the media files move
	Song& song = *owner;
	run(song.client, "project.set", {{"name", "Song"}});
	const ObjectId drums = song.addClip(song.addMedia(elsewhere / "drums.wav"));
	const ObjectId bass = song.addClip(song.addMedia(elsewhere / "sub" / "bass.wav"));
	const ObjectId other = song.addClip(song.addMedia(elsewhere / "other" / "drums.wav"));
	song.addEvent(drums, 0, 1000, 20000);
	song.addEvent(bass, 15000, 0, 24000);
	song.addEvent(other, 40000, 500, 10000);
	const Json before = run(song.client, "project.get");
	const std::vector<std::vector<float>> played = render(song.client, 60000);

	const fs::path folder = dir.path() / "backup";
	const Json result = backup(song.client, {{"folder", utf8(folder)}, {"name", "Song Backup"}});
	CHECK(result.at("missing").empty());
	const fs::path file = folder / "Song Backup.dawproject";
	CHECK(result.at("file") == utf8(file));
	CHECK(filesIn(folder) ==
		std::set<std::string>{"Song Backup.dawproject", "Audio/drums.wav", "Audio/drums-2.wav", "Audio/bass.wav"});
	// The project stays as it was, with its own media.
	CHECK(run(song.client, "project.get") == before);
	// The project file refers to the media relative to itself.
	const std::string xml = readZip(utf8(file)).at("project.xml");
	CHECK_THAT(xml, ContainsSubstring("path=\"Audio/bass.wav\""));
	CHECK_THAT(xml, !ContainsSubstring(utf8(elsewhere.filename())));

	// Another machine: the folder is somewhere else and the original media are gone.
	owner.reset();
	const fs::path moved = dir.path() / "moved";
	fs::rename(folder, moved);
	fs::remove_all(elsewhere);
	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", utf8(moved / "Song Backup.dawproject")}});
	Json after = run(client, "project.get");
	REQUIRE(after.at("media").size() == 3);
	for (Json& media : after.at("media"))
	{
		const std::string path = media.at("path").get<std::string>();
		INFO(path);
		CHECK(inside(path, moved / "Audio"));
		CHECK(fs::exists(fs::u8path(path)));
		media["path"] = nullptr;
	}
	Json expected = before;
	for (Json& media : expected.at("media"))
		media["path"] = nullptr;
	expected["name"] = "Song Backup";
	CHECK(after == expected);
	CHECK(render(client, 60000) == played);
}

TEST_CASE("a backup takes track pictures to a clean machine", "[integration]")
{
	const test::TempDir dir;
	const fs::path library = dir.path() / "library";
	fs::create_directories(library / "other");
	std::ofstream(library / "guitar.png") << "first picture";
	std::ofstream(library / "other" / "guitar.png") << "second picture";
	Song song;
	const ObjectId shared = idOf(run(song.client, "track.add", {{"type", "folder"}}), "track");
	const ObjectId other = idOf(run(song.client, "track.add", {{"type", "audio"}}), "track");
	const ObjectId missing = idOf(run(song.client, "track.add", {{"type", "audio"}}), "track");
	for (const ObjectId track : {song.track, shared})
		run(song.client, "track.set", {{"track", track}, {"picture", utf8(library / "guitar.png")}});
	run(song.client, "track.set", {{"track", other}, {"picture", utf8(library / "other" / "guitar.png")}});
	const std::string gone = utf8(library / "gone.png");
	run(song.client, "track.set", {{"track", missing}, {"picture", gone}});
	const Json before = run(song.client, "project.get");
	const fs::path folder = dir.path() / "backup";
	const Json result = backup(song.client, {{"folder", utf8(folder)}, {"name", "Pictures"}});
	CHECK(result.at("files") == 2);
	CHECK(result.at("missing") == Json::array({{{"track", missing}, {"path", gone}, {"picture", true}}}));
	CHECK(run(song.client, "project.get") == before);
	CHECK(filesIn(folder) ==
		std::set<std::string>{"Pictures.dawproject", "Track Pictures/guitar.png", "Track Pictures/guitar-2.png"});
	const Json saved = Json::parse(readZip(utf8(folder / "Pictures.dawproject")).at("gnubase.json"));
	CHECK(saved.at("pictures").at(std::to_string(song.track)) == "Track Pictures/guitar.png");
	const fs::path moved = dir.path() / "moved";
	fs::rename(folder, moved);
	fs::remove_all(library);
	run(song.client, "project.load", {{"path", utf8(moved / "Pictures.dawproject")}});
	const Json tracks = run(song.client, "project.get").at("tracks");
	CHECK(tracks.at(0).at("picture") == utf8(moved / "Track Pictures" / "guitar.png"));
	CHECK(tracks.at(1).at("picture") == tracks.at(0).at("picture"));
	CHECK(test::readText(fs::u8path(tracks.at(0).at("picture").get<std::string>())) == "first picture");
	CHECK(test::readText(fs::u8path(tracks.at(2).at("picture").get<std::string>())) == "second picture");
	CHECK(tracks.at(3).at("picture") == gone);
}

TEST_CASE("preparing an archive gathers track pictures as one undo step", "[integration]")
{
	const test::TempDir dir;
	const fs::path library = dir.path() / "library";
	const fs::path folder = dir.path() / "project";
	fs::create_directories(library / "other");
	fs::create_directories(folder / "Track Pictures");
	std::ofstream(library / "guitar.png") << "first picture";
	std::ofstream(library / "other" / "guitar.png") << "second picture";
	std::ofstream(folder / "Track Pictures" / "guitar.png") << "existing picture";
	Song song;
	const auto add = [&] { return idOf(run(song.client, "track.add", {{"type", "audio"}}), "track"); };
	const ObjectId shared = add();
	const ObjectId other = add();
	const ObjectId insideTrack = add();
	const ObjectId missing = add();
	for (const ObjectId track : {song.track, shared})
		run(song.client, "track.set", {{"track", track}, {"picture", utf8(library / "guitar.png")}});
	run(song.client, "track.set", {{"track", other}, {"picture", utf8(library / "other" / "guitar.png")}});
	run(song.client, "track.set",
		{{"track", insideTrack}, {"picture", utf8(folder / "Track Pictures" / "guitar.png")}});
	const std::string gone = utf8(library / "gone.png");
	run(song.client, "track.set", {{"track", missing}, {"picture", gone}});
	writeNoise(library / "take.wav", 48);
	const ObjectId media = song.addMedia(library / "take.wav");
	const fs::path file = folder / "Pictures.dawproject";
	run(song.client, "project.save", {{"path", utf8(file)}, {"embedMedia", false}});
	const Json before = run(song.client, "project.get");
	CHECK(runJob(song.client, "media.prepareArchive", {{"media", Json::array()}}).at("copied").empty());
	const Json result = runJob(song.client, "media.prepareArchive", Json::object());
	REQUIRE(result.at("copied").size() == 3);
	CHECK(result.at("missing") == Json::array({{{"tracks", {missing}}, {"path", gone}, {"picture", true}}}));
	const Json after = run(song.client, "project.get");
	CHECK(after.at("tracks").at(0).at("picture") == utf8(folder / "Track Pictures" / "guitar-2.png"));
	CHECK(after.at("tracks").at(1).at("picture") == after.at("tracks").at(0).at("picture"));
	CHECK(after.at("tracks").at(2).at("picture") == utf8(folder / "Track Pictures" / "guitar-3.png"));
	CHECK(after.at("tracks").at(3) == before.at("tracks").at(3));
	CHECK(after.at("media").at(0).at("id") == media);
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get") == before);
	run(song.client, "history.redo");
	CHECK(run(song.client, "project.get") == after);
	run(song.client, "project.save", {{"path", utf8(file)}, {"embedMedia", false}});
	const fs::path moved = dir.path() / "moved";
	fs::rename(folder, moved);
	fs::remove_all(library);
	run(song.client, "project.load", {{"path", utf8(moved / "Pictures.dawproject")}});
	const Json tracks = run(song.client, "project.get").at("tracks");
	CHECK(test::readText(fs::u8path(tracks.at(0).at("picture").get<std::string>())) == "first picture");
	CHECK(test::readText(fs::u8path(tracks.at(2).at("picture").get<std::string>())) == "second picture");
	CHECK(test::readText(fs::u8path(tracks.at(3).at("picture").get<std::string>())) == "existing picture");
}

TEST_CASE("backups and archives report unreadable track pictures", "[integration]")
{
	const test::TempDir dir;
	const fs::path picture = dir.path() / "locked.png";
	std::ofstream(picture) << "picture";
	Song song;
	run(song.client, "track.set", {{"track", song.track}, {"picture", utf8(picture)}});
	fs::create_directories(dir.path() / "project");
	run(song.client, "project.save",
		{{"path", utf8(dir.path() / "project" / "Song.dawproject")}, {"embedMedia", false}});
	const Json before = run(song.client, "project.get");
	const test::Unreadable locked(picture);
	if (!locked.active())
		SKIP("the file system cannot prevent this file from being read");
	const Json backed = backup(song.client, {{"folder", utf8(dir.path() / "backup")}});
	CHECK(backed.at("files") == 0);
	CHECK(backed.at("missing") == Json::array({{{"track", song.track}, {"path", utf8(picture)}, {"picture", true}}}));
	const Json archived = runJob(song.client, "media.prepareArchive", Json::object());
	CHECK(archived.at("copied").empty());
	CHECK(archived.at("missing") ==
		Json::array({{{"tracks", {song.track}}, {"path", utf8(picture)}, {"picture", true}}}));
	CHECK(run(song.client, "project.get") == before);
}

TEST_CASE("a backup reports a missing picture inside its destination without replacing it", "[integration]")
{
	const test::TempDir dir;
	const fs::path picture = dir.path() / "guitar.png";
	std::ofstream(picture) << "picture";
	const fs::path folder = dir.path() / "backup";
	const fs::path missing = folder / "Track Pictures" / "guitar.png";
	Song song;
	run(song.client, "track.set", {{"track", song.track}, {"picture", utf8(missing)}});
	const ObjectId existing = idOf(run(song.client, "track.add", {{"type", "audio"}}), "track");
	run(song.client, "track.set", {{"track", existing}, {"picture", utf8(picture)}});
	const Json result = backup(song.client, {{"folder", utf8(folder)}, {"name", "Pictures"}});
	CHECK(result.at("missing") == Json::array({{{"track", song.track}, {"path", utf8(missing)}, {"picture", true}}}));
	CHECK(!fs::exists(missing));
	run(song.client, "project.load", {{"path", utf8(folder / "Pictures.dawproject")}});
	const Json tracks = run(song.client, "project.get").at("tracks");
	CHECK(tracks.at(0).at("picture") == utf8(missing));
	CHECK(test::readText(fs::u8path(tracks.at(1).at("picture").get<std::string>())) == "picture");
}

TEST_CASE("a backup names its project and file", "[integration]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "take.wav", 4800);
	Song song;
	run(song.client, "project.set", {{"name", "My Song"}});
	song.addEvent(song.addClip(song.addMedia(dir.path() / "take.wav")), 0, 0, 4800);

	// Without a name, the backup is named after the project, as project.location says, where the UI takes it from.
	CHECK(run(song.client, "project.location").at("name") == "My Song");
	const Json result = backup(song.client, {{"folder", utf8(dir.path() / "a")}});
	CHECK(result.at("file") == utf8(dir.path() / "a" / "My Song.dawproject"));

	// Once the project has a file, after that file, also when it doesn't end in .dawproject.
	run(song.client, "project.save", {{"path", utf8(dir.path() / "Session 3.dawproject")}});
	CHECK(run(song.client, "project.location").at("name") == "Session 3");
	CHECK(backup(song.client, {{"folder", utf8(dir.path() / "b")}}).at("file") ==
		utf8(dir.path() / "b" / "Session 3.dawproject"));
	run(song.client, "project.save", {{"path", utf8(dir.path() / "Session 4.song")}});
	CHECK(run(song.client, "project.location").at("name") == "Session 4.song");

	// A new name is the backup project's name too.
	backup(song.client, {{"folder", utf8(dir.path() / "c")}, {"name", "Final"}});
	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", utf8(dir.path() / "c" / "Final.dawproject")}});
	CHECK(run(client, "project.get").at("name") == "Final");
}

TEST_CASE("a backup's default name is one that files can have on every platform", "[integration]")
{
	const test::TempDir dir;
	Song song;

	// After a project named as a device on Windows, the file gets a name of its own, while names that only begin like
	// one are file names like any other.
	int folder = 0;
	const std::vector<std::pair<std::string, std::string>> projects{{"CON", "_CON.dawproject"},
		{"lpt1.mix", "_lpt1.mix.dawproject"}, {"CONSOLE", "CONSOLE.dawproject"}, {"COM10", "COM10.dawproject"},
		{"Song. .", "Song.dawproject"}};
	for (const auto& [name, file] : projects)
	{
		INFO(name);
		run(song.client, "project.set", {{"name", name}});
		const fs::path into = dir.path() / std::to_string(++folder);
		CHECK(backup(song.client, {{"folder", utf8(into)}}).at("file") == utf8(into / fs::u8path(file)));
	}

	// After a project file, its whole name without the .dawproject extension, and without the dots and spaces at its
	// end and the extension before them, which project.save keeps on Linux and macOS while Windows drops them (#706).
	const std::vector<std::pair<std::string, std::string>> files{{"Take v2.1", "Take v2.1.dawproject"},
		{"Session.dawproject.", "Session.dawproject"}, {"Mix.DAWPROJECT .", "Mix.dawproject"},
		{u8"Für Elise v2", u8"Für Elise v2.dawproject"}};
	for (const auto& [name, file] : files)
	{
		INFO(name);
		run(song.client, "project.save", {{"path", utf8(dir.path() / fs::u8path(name))}});
		const fs::path into = dir.path() / std::to_string(++folder);
		CHECK(backup(song.client, {{"folder", utf8(into)}}).at("file") == utf8(into / fs::u8path(file)));
	}
}

TEST_CASE("minimized audio files keep the used ranges with their handles, sample for sample", "[integration]")
{
	const test::TempDir dir;
	const fs::path take = dir.path() / "take.wav";
	writeNoise(take, 480000); // 10 s
	const fs::path loop = dir.path() / "loop.wav";
	writeNoise(loop, 48000, 2, 7, SampleFormat::Float32);

	Song song;
	const ObjectId takeMedia = song.addMedia(take);
	const ObjectId clip = song.addClip(takeMedia);
	const ObjectId loopClip = song.addClip(song.addMedia(loop));
	// Two events whose ranges overlap with their handles, one far away.
	song.addEvent(clip, 0, 48000, 24000);
	song.addEvent(clip, 30000, 72400, 10000);
	song.addEvent(clip, 50000, 400000, 4800);
	// An event that starts at the beginning of the file and one that ends at its end: handles stop there.
	song.addEvent(loopClip, 70000, 0, 1000);
	song.addEvent(loopClip, 80000, 47000, 1000);
	const int64_t frames = 90000;
	const std::vector<std::vector<float>> played = render(song.client, frames);

	const fs::path folder = dir.path() / "backup";
	const Json result = backup(song.client, {{"folder", utf8(folder)}, {"minimize", true}, {"handles", 0.01}});
	CHECK(result.at("missing").empty());

	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", result.at("file").get<std::string>()}});
	const Json project = run(client, "project.get");
	const std::string minimized = utf8(folder / "Audio" / "take.wav");
	// 480 handle frames on each side: [47520, 82880) and [399520, 405280).
	CHECK(framesOf(minimized) == (82880 - 47520) + (405280 - 399520));
	CHECK(framesOf(utf8(folder / "Audio" / "loop.wav")) == 1480 + 1480);
	CHECK(AudioFileReader::open(minimized)->info().sampleFormat == SampleFormat::Int24);

	// Every event plays the same frames from the minimized file as from the original.
	const Json& events = project.at("audioEvents");
	const Json original = run(song.client, "project.get").at("audioEvents");
	REQUIRE(events.size() == original.size());
	for (size_t i = 0; i < events.size(); ++i)
	{
		const Json& media = project.at("media")[i < 3 ? 0 : 1];
		const std::string source = utf8(i < 3 ? take : loop);
		const int64_t length = events[i].at("length").get<int64_t>();
		CHECK(length == original[i].at("length").get<int64_t>());
		const int handle = 480;
		const int64_t before = std::min<int64_t>(handle, original[i].at("offset").get<int64_t>());
		const test::AudioDiff diff =
			test::compareAudio(readFrames(media.at("path").get<std::string>(),
								   events[i].at("offset").get<int64_t>() - before, before + length + handle),
				readFrames(source, original[i].at("offset").get<int64_t>() - before, before + length + handle), 0.0f);
		INFO("event " << i << ": " << diff.report);
		CHECK(diff.equal);
	}
	CHECK(render(client, frames) == played);
}

TEST_CASE("a backup can leave out unused media", "[integration]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "used.wav", 4800, 2, 1);
	writeNoise(dir.path() / "unused clip.wav", 4800, 2, 2);
	writeNoise(dir.path() / "no clip.wav", 4800, 2, 3);
	Song song;
	const ObjectId used = song.addClip(song.addMedia(dir.path() / "used.wav"));
	song.addClip(song.addMedia(dir.path() / "unused clip.wav"));
	song.addMedia(dir.path() / "no clip.wav");
	song.addClip(song.addMedia(dir.path() / "used.wav")); // a second clip of the same file, unused
	song.addEvent(used, 0, 0, 4800);

	// By default every media file goes along.
	backup(song.client, {{"folder", utf8(dir.path() / "all")}});
	CHECK(filesIn(dir.path() / "all" / "Audio").size() == 4);

	const fs::path folder = dir.path() / "used";
	const Json result = backup(song.client, {{"folder", utf8(folder)}, {"removeUnused", true}});
	CHECK(filesIn(folder / "Audio") == std::set<std::string>{"used.wav"});
	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", result.at("file").get<std::string>()}});
	const Json project = run(client, "project.get");
	CHECK(project.at("media").size() == 1);
	REQUIRE(project.at("clips").size() == 1);
	CHECK(project.at("clips")[0].at("id") == used);
	CHECK(project.at("audioEvents").size() == 1);
}

TEST_CASE("a backup keeps the samples of sampler tracks whole, also unused and minimized", "[integration]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "take.wav", 48000, 2, 1);
	writeNoise(dir.path() / "hit.wav", 4800, 1, 2);
	Song song;
	const ObjectId take = song.addClip(song.addMedia(dir.path() / "take.wav"));
	const ObjectId hit = song.addClip(song.addMedia(dir.path() / "hit.wav"));
	// The take shares its file with an event, the hit is only a sampler's.
	song.addEvent(take, 0, 0, 4800);
	run(song.client, "sampler.create", {{"clip", take}, {"start", 24000}, {"end", 36000}});
	run(song.client, "sampler.create", {{"clip", hit}});
	const Json before = run(song.client, "project.get");

	const fs::path folder = dir.path() / "backup";
	const Json result =
		backup(song.client, {{"folder", utf8(folder)}, {"removeUnused", true}, {"minimize", true}, {"handles", 0.01}});
	CHECK(result.at("missing").empty());
	CHECK(filesIn(folder / "Audio") == std::set<std::string>{"hit.wav", "take.wav"});
	CHECK(sameFiles(folder / "Audio" / "take.wav", dir.path() / "take.wav"));
	CHECK(sameFiles(folder / "Audio" / "hit.wav", dir.path() / "hit.wav"));

	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", result.at("file").get<std::string>()}});
	const Json project = run(client, "project.get");
	CHECK(project.at("clips").size() == 2);
	// The samplers play the same clips with the same settings, so the same ranges of the same audio.
	for (const Json& channel : before.at("channels"))
		if (channel.at("instrument") == "sampler")
		{
			const auto copy = std::find_if(project.at("channels").begin(), project.at("channels").end(),
				[&channel](const Json& item) { return item.at("id") == channel.at("id"); });
			REQUIRE(copy != project.at("channels").end());
			CHECK(copy->at("sample") == channel.at("sample"));
			CHECK(copy->at("instrumentParameters") == channel.at("instrumentParameters"));
		}
}

TEST_CASE("missing media are reported and the rest is backed up", "[integration]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "here.wav", 4800);
	Song song;
	const ObjectId here = song.addClip(song.addMedia(dir.path() / "here.wav"));
	const std::string gone = utf8(dir.path() / "gone.wav");
	const ObjectId goneMedia = idOf(
		run(song.client, "media.add", {{"path", gone}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 48000}}),
		"media");
	song.addEvent(here, 0, 0, 4800);
	song.addEvent(song.addClip(goneMedia), 10000, 0, 4800);

	for (const bool minimize : {false, true})
	{
		INFO("minimize " << minimize);
		const fs::path folder = dir.path() / (minimize ? "minimized" : "whole");
		const Json result = backup(song.client, {{"folder", utf8(folder)}, {"minimize", minimize}});
		REQUIRE(result.at("missing").size() == 1);
		CHECK(result.at("missing")[0].at("media") == goneMedia);
		CHECK(result.at("missing")[0].at("path") == gone);
		CHECK(filesIn(folder / "Audio") == std::set<std::string>{"here.wav"});

		// The backup still opens; the missing file keeps its old path, so it can be found later.
		Engine engine;
		Client client(engine);
		run(client, "project.load", {{"path", result.at("file").get<std::string>()}});
		const Json project = run(client, "project.get");
		REQUIRE(project.at("media").size() == 2);
		CHECK(project.at("media")[1].at("path") == gone);
		CHECK(project.at("audioEvents").size() == 2);
	}
}

TEST_CASE("a backup reports its progress and can be cancelled", "[integration][slow]")
{
	const test::TempDir dir;
	const fs::path big = dir.path() / "big.wav";
	writeNoise(big, int64_t{48000} * 60, 2, 1, SampleFormat::Float32); // 23 MB
	Song song;
	for (int i = 0; i < 8; ++i)
		song.addEvent(song.addClip(song.addMedia(big)), 0, 0, 1000);

	// Progress events count up to 1.
	const uint64_t first =
		run(song.client, "project.backup", {{"folder", utf8(dir.path() / "done")}}).at("job").at("id").get<uint64_t>();
	std::vector<Json> progress;
	CHECK(waitForJob(song.client, first, &progress).at("progress") == 1.0);
	REQUIRE(!progress.empty());
	for (size_t i = 1; i < progress.size(); ++i)
		CHECK(progress[i].at("progress") >= progress[i - 1].at("progress"));

	// Cancelled, a backup leaves nothing behind. It is held at its first progress until job.cancel ran, so that it
	// can't end first (#1154).
	const fs::path folder = dir.path() / "cancelled";
	const auto cancel = [](Client& client)
	{
		return [&client](uint64_t job)
		{ CHECK(run(client, "job.cancel", {{"job", job}}).at("job").at("state") == "running"); };
	};
	const Json cancelled =
		whileHeld(song.engine, song.client, "project.backup", {{"folder", utf8(folder)}}, cancel(song.client));
	CHECK(cancelled.at("state") == "cancelled");
	CHECK(!fs::exists(folder));
	CHECK(run(song.client, "job.list").at("jobs").size() == 2);

	// So does one cancelled while it copies the project's Mixdown folder, with the folders it made in there. A project
	// without media starts copying the Mixdown folder at once, and its first progress event comes once the folders
	// for the first file are made: it is held there and cancelled. Into a folder that was there, which stays, empty.
	Song saved;
	fs::create_directories(dir.path() / "project" / "Mixdown" / "Stems");
	for (const char* name : {"a.wav", "b.wav", "c.wav", "d.wav"})
		fs::copy_file(big, dir.path() / "project" / "Mixdown" / "Stems" / name);
	run(saved.client, "project.save", {{"path", utf8(dir.path() / "project" / "Song.dawproject")}});
	const fs::path mixdowns = dir.path() / "cancelled mixdowns";
	fs::create_directories(mixdowns);
	CHECK(whileHeld(saved.engine, saved.client, "project.backup", {{"folder", utf8(mixdowns)}}, cancel(saved.client))
			  .at("state") == "cancelled");
	CHECK(fs::is_directory(mixdowns));
	CHECK(fs::is_empty(mixdowns));
}

TEST_CASE("a backup goes into an empty folder", "[integration]")
{
	const test::TempDir dir;
	Song song;
	fs::create_directories(dir.path() / "full");
	test::writeWav(dir.path() / "full" / "something.wav", {{0.0f}, 1, 48000});
	CHECK_THAT(
		reject(song.client, "project.backup", {{"folder", utf8(dir.path() / "full")}}), ContainsSubstring("empty"));
	CHECK_THAT(reject(song.client, "project.backup", {{"folder", ""}}), ContainsSubstring("folder"));
	for (const char* name :
		{"", "a/b", "a\\b", "..", "x:y", "Song.", "Song ", "CON", "nul", "Aux.mix", "com1 .x", "LPT9", "COM\xC2\xB9"})
	{
		INFO(name);
		CHECK_THAT(reject(song.client, "project.backup", {{"folder", utf8(dir.path() / "new")}, {"name", name}}),
			ContainsSubstring("name"));
	}
	CHECK_THAT(reject(song.client, "project.backup", {{"folder", utf8(dir.path() / "new")}, {"handles", -1.0}}),
		ContainsSubstring("handles"));
	CHECK_THAT(reject(song.client, "job.cancel", {{"job", 999}}), ContainsSubstring("999"));

	// An existing empty folder is fine.
	fs::create_directories(dir.path() / "empty");
	backup(song.client, {{"folder", utf8(dir.path() / "empty")}});
	CHECK(fs::exists(dir.path() / "empty" / "Untitled.dawproject"));
}

TEST_CASE("a backup takes the project's Mixdown folder along, unless asked not to", "[integration]")
{
	const test::TempDir dir;
	const fs::path project = dir.path() / "Song";
	fs::create_directories(project);
	Song song;
	run(song.client, "project.save", {{"path", utf8(project / "Song.dawproject")}});

	// A project without a Mixdown folder backs up without one.
	backup(song.client, {{"folder", utf8(dir.path() / "none")}});
	CHECK(filesIn(dir.path() / "none") == std::set<std::string>{"Song.dawproject"});

	// The folder that File > Export > Audio Mixdown suggests, with what is in it, folders too.
	writeNoise(project / "Mixdown" / "Song.wav", 4800, 2, 1);
	writeNoise(project / "Mixdown" / "Stems" / "Drums.wav", 4800, 2, 2);
	const std::set<std::string> withMixdown{"Song.dawproject", "Mixdown/Song.wav", "Mixdown/Stems/Drums.wav"};
	backup(song.client, {{"folder", utf8(dir.path() / "with")}});
	CHECK(filesIn(dir.path() / "with") == withMixdown);
	CHECK(sameFiles(
		dir.path() / "with" / "Mixdown" / "Stems" / "Drums.wav", project / "Mixdown" / "Stems" / "Drums.wav"));

	backup(song.client, {{"folder", utf8(dir.path() / "without")}, {"skipMixdown", true}});
	CHECK(filesIn(dir.path() / "without") == std::set<std::string>{"Song.dawproject"});

	// A backup into the Mixdown folder doesn't back itself up.
	const fs::path inside = project / "Mixdown" / "Backup";
	backup(song.client, {{"folder", utf8(inside)}});
	CHECK(filesIn(inside) == withMixdown);
}

TEST_CASE("a backup takes every file of the Mixdown folder along and reports those it can't read", "[integration]")
{
	const test::TempDir dir;
	const fs::path project = dir.path() / "Song";
	Song song;
	fs::create_directories(project);
	run(song.client, "project.save", {{"path", utf8(project / "Song.dawproject")}});
	const fs::path mixdown = project / "Mixdown";
	writeNoise(mixdown / "Song.wav", 4800, 2, 1);
	writeNoise(mixdown / "Locked.wav", 4800, 2, 2);
	fs::create_directories(mixdown / "Empty" / "Inner");

	// Names that differ only in case, where the file system has them (not on Windows and macOS): both go along, each
	// under a name of its own, which no backup drive takes for the same.
	writeNoise(mixdown / "Stems" / "Drums.wav", 4800, 2, 3);
	writeNoise(mixdown / "Stems" / "drums.wav", 4800, 2, 4);
	const bool caseSensitive = !sameFiles(mixdown / "Stems" / "Drums.wav", mixdown / "Stems" / "drums.wav");
	// So do a file and a folder whose names differ only in case, which can't be both on such a drive: the folder
	// that comes second gets a free name too, rather than failing the backup (#1001).
	if (caseSensitive)
	{
		std::ofstream(mixdown / "Notes") << "notes";
		writeNoise(mixdown / "notes" / "Take.wav", 4800, 2, 5);
	}

	// A file that another program locks, or that may not be read, is reported as missing, and the rest is backed up.
	const test::Unreadable locked(mixdown / "Locked.wav");
	const Json result = backup(song.client, {{"folder", utf8(dir.path() / "Backup")}});
	std::set<std::string> expected{"Song.dawproject", "Mixdown/Song.wav", "Mixdown/Stems/Drums.wav"};
	if (caseSensitive)
		expected.insert({"Mixdown/Stems/drums-2.wav", "Mixdown/Notes", "Mixdown/notes-2/Take.wav"});
	if (locked.active())
	{
		REQUIRE(result.at("missing").size() == 1);
		CHECK(result.at("missing")[0] == Json{{"path", utf8(mixdown / "Locked.wav")}});
	}
	else
	{
		expected.insert("Mixdown/Locked.wav");
		CHECK(result.at("missing").empty());
	}
	CHECK(filesIn(dir.path() / "Backup") == expected);
	CHECK(sameFiles(dir.path() / "Backup" / "Mixdown" / "Stems" / "Drums.wav", mixdown / "Stems" / "Drums.wav"));
	if (caseSensitive)
		CHECK(sameFiles(dir.path() / "Backup" / "Mixdown" / "Stems" / "drums-2.wav", mixdown / "Stems" / "drums.wav"));
	// Empty folders go along too.
	CHECK(fs::is_directory(dir.path() / "Backup" / "Mixdown" / "Empty" / "Inner"));
}

TEST_CASE("a backup leaves out the folders in the Mixdown folder that it can't list, and reports them", "[integration]")
{
	const test::TempDir dir;
	const fs::path project = dir.path() / "Song";
	Song song;
	fs::create_directories(project);
	run(song.client, "project.save", {{"path", utf8(project / "Song.dawproject")}});
	const fs::path mixdown = project / "Mixdown";
	writeNoise(mixdown / "Song.wav", 4800, 2, 1);
	writeNoise(mixdown / "Hidden" / "Take.wav", 4800, 2, 2);
	const test::Unreadable hidden(mixdown / "Hidden");
	if (!hidden.active())
		SKIP("the folder can be listed here anyway, e.g. by root");

	const Json result = backup(song.client, {{"folder", utf8(dir.path() / "Backup")}});
	CHECK(result.at("missing") == Json::array({{{"path", utf8(mixdown / "Hidden")}, {"folder", true}}}));
	CHECK(filesIn(dir.path() / "Backup") == std::set<std::string>{"Song.dawproject", "Mixdown/Song.wav"});
	CHECK(!fs::exists(dir.path() / "Backup" / "Mixdown" / "Hidden")); // not recreated empty
}

TEST_CASE("a backup doesn't follow links to folders in the Mixdown folder", "[integration]")
{
	const test::TempDir dir;
	const fs::path project = dir.path() / "Song";
	fs::create_directories(project);
	Song song;
	run(song.client, "project.save", {{"path", utf8(project / "Song.dawproject")}});
	writeNoise(project / "Mixdown" / "Song.wav", 4800, 2, 1);
	// A link to the project folder, which holds the Mixdown folder and so the link again.
	std::error_code error;
	fs::create_directory_symlink(project, project / "Mixdown" / "Project", error);
	if (error)
		SKIP("links can't be made here: " + error.message());

	backup(song.client, {{"folder", utf8(dir.path() / "Backup")}});
	CHECK(filesIn(dir.path() / "Backup") == std::set<std::string>{"Song.dawproject", "Mixdown/Song.wav"});
}

TEST_CASE("media can be copied into the project folder when they are added", "[integration]")
{
	const test::TempDir dir;
	const fs::path elsewhere = dir.path() / "library";
	writeNoise(elsewhere / "take.wav", 4800);
	Song song;
	CHECK_THAT(reject(song.client, "media.add", {{"path", utf8(elsewhere / "take.wav")}, {"copy", true}}),
		ContainsSubstring("save"));

	const fs::path project = dir.path() / "project";
	fs::create_directories(project);
	const std::string file = utf8(project / "Song.dawproject");
	run(song.client, "project.save", {{"path", file}, {"embedMedia", false}});
	CHECK(run(song.client, "project.location") ==
		Json{{"file", file}, {"folder", utf8(project)}, {"mediaFolder", utf8(project / "Audio")}, {"name", "Song"},
			{"autoSaveOf", nullptr}, {"warnings", Json::array()}});
	// The file is added at once where it is, and copied by a job, which then points the media file at the copy.
	const Json added = run(song.client, "media.add", {{"path", utf8(elsewhere / "take.wav")}, {"copy", true}});
	const ObjectId media = idOf(added, "media");
	CHECK(added.at("media").at("path") == utf8(elsewhere / "take.wav"));
	CHECK(added.at("media").at("length") == 4800);
	REQUIRE(added.at("job").is_object());
	CHECK(added.at("job").at("kind") == "media.add");
	const Json copied = waitForJob(song.client, added.at("job").at("id").get<uint64_t>());
	REQUIRE(copied.at("state") == "done");
	const std::string copy = utf8(project / "Audio" / "take.wav");
	CHECK(copied.at("result") ==
		Json{{"copied", Json::array({{{"media", media}, {"from", utf8(elsewhere / "take.wav")}, {"to", copy}}})},
			{"missing", Json::array()}, {"changed", Json::array()}, {"changedTracks", Json::array()}});
	CHECK(run(song.client, "project.get").at("media")[0].at("path") == copy);
	CHECK(sameFiles(project / "Audio" / "take.wav", elsewhere / "take.wav"));
	// Pointing it at the copy is an undo step of its own.
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Copy media file into the project");
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get").at("media")[0].at("path") == utf8(elsewhere / "take.wav"));
	run(song.client, "history.redo");

	// A second copy gets a name of its own; a file already in the project folder stays where it is, without a job.
	const Json second = run(song.client, "media.add", {{"path", utf8(elsewhere / "take.wav")}, {"copy", true}});
	CHECK(waitForJob(song.client, second.at("job").at("id").get<uint64_t>()).at("result").at("copied")[0].at("to") ==
		utf8(project / "Audio" / "take-2.wav"));
	const Json inside = run(song.client, "media.add", {{"path", copy}, {"copy", true}});
	CHECK(inside.at("media").at("path") == copy);
	CHECK(inside.at("job").is_null());
	CHECK(run(song.client, "media.add", {{"path", copy}}).at("job").is_null());
	// A file that isn't there or isn't audio is refused and not copied.
	CHECK_THAT(reject(song.client, "media.add",
				   {{"path", utf8(elsewhere / "gone.wav")}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 10},
					   {"copy", true}}),
		ContainsSubstring("gone.wav"));
	test::writeWav(elsewhere / "fine.wav", {{0.0f}, 1, 48000});
	fs::copy_file(elsewhere / "fine.wav", elsewhere / "broken.wav");
	fs::resize_file(elsewhere / "broken.wav", 10);
	reject(song.client, "media.add", {{"path", utf8(elsewhere / "broken.wav")}, {"copy", true}});
	CHECK(!fs::exists(project / "Audio" / "broken.wav"));

	run(song.client, "project.new");
	CHECK(run(song.client, "project.location") ==
		Json{{"file", nullptr}, {"folder", nullptr}, {"mediaFolder", nullptr}, {"name", "Untitled"},
			{"autoSaveOf", nullptr}, {"warnings", Json::array()}});
}

TEST_CASE("media.prepareArchive copies only the media files given", "[integration]")
{
	const test::TempDir dir;
	const fs::path elsewhere = dir.path() / "library";
	writeNoise(elsewhere / "a.wav", 4800, 2, 1);
	writeNoise(elsewhere / "b.wav", 4800, 2, 2);
	const fs::path project = dir.path() / "project";
	Song song;
	const ObjectId a = song.addMedia(elsewhere / "a.wav");
	song.addMedia(elsewhere / "b.wav");
	fs::create_directories(project);
	run(song.client, "project.save", {{"path", utf8(project / "Song.dawproject")}, {"embedMedia", false}});
	CHECK_THAT(reject(song.client, "media.prepareArchive", {{"media", {123456}}}), ContainsSubstring("123456"));
	const Json result = runJob(song.client, "media.prepareArchive", {{"media", {a}}});
	REQUIRE(result.at("copied").size() == 1);
	CHECK(result.at("copied")[0].at("media") == a);
	CHECK(fs::exists(project / "Audio" / "a.wav"));
	CHECK(!fs::exists(project / "Audio" / "b.wav"));
}

TEST_CASE("preparing an archive gathers the media in the project folder", "[integration]")
{
	const test::TempDir dir;
	const fs::path elsewhere = dir.path() / "library";
	writeNoise(elsewhere / "a.wav", 4800, 2, 1);
	writeNoise(elsewhere / "b.wav", 4800, 2, 2);
	const fs::path project = dir.path() / "project";
	writeNoise(project / "Audio" / "inside.wav", 4800, 2, 3);
	auto owner = std::make_unique<Song>(); // closed before the media files move
	Song& song = *owner;
	CHECK_THAT(reject(song.client, "media.prepareArchive", Json::object()), ContainsSubstring("save"));

	const ObjectId a = song.addMedia(elsewhere / "a.wav");
	const ObjectId b = song.addMedia(elsewhere / "b.wav");
	const ObjectId in = song.addMedia(project / "Audio" / "inside.wav");
	const std::string gone = utf8(elsewhere / "gone.wav");
	const ObjectId missing =
		idOf(run(song.client, "media.add", {{"path", gone}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 10}}),
			"media");
	song.addEvent(song.addClip(a), 0, 0, 4800);
	song.addEvent(song.addClip(b), 4800, 0, 4800);
	song.addEvent(song.addClip(in), 9600, 0, 4800);
	const std::string file = utf8(project / "Song.dawproject");
	run(song.client, "project.save", {{"path", file}, {"embedMedia", false}});
	const std::vector<std::vector<float>> played = render(song.client, 15000);

	const Json result = runJob(song.client, "media.prepareArchive", Json::object());
	REQUIRE(result.at("copied").size() == 2);
	CHECK(result.at("changed").empty());
	CHECK(result.at("copied")[0] ==
		Json{{"media", a}, {"from", utf8(elsewhere / "a.wav")}, {"to", utf8(project / "Audio" / "a.wav")}});
	CHECK(result.at("missing") == Json::array({{{"media", missing}, {"path", gone}}}));
	Json media = run(song.client, "project.get").at("media");
	CHECK(media[0].at("path") == utf8(project / "Audio" / "a.wav"));
	CHECK(media[1].at("path") == utf8(project / "Audio" / "b.wav"));
	CHECK(media[2].at("path") == utf8(project / "Audio" / "inside.wav"));
	CHECK(media[3].at("path") == gone);

	// One undo step, which puts the paths back.
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Prepare archive");
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get").at("media")[0].at("path") == utf8(elsewhere / "a.wav"));
	run(song.client, "history.redo");

	// Saved again, the project folder can move.
	run(song.client, "project.save", {{"path", file}, {"embedMedia", false}});
	owner.reset();
	const fs::path moved = dir.path() / "moved";
	fs::rename(project, moved);
	fs::remove_all(elsewhere);
	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", utf8(moved / "Song.dawproject")}});
	media = run(client, "project.get").at("media");
	CHECK(media[0].at("path") == utf8(moved / "Audio" / "a.wav"));
	CHECK(media[2].at("path") == utf8(moved / "Audio" / "inside.wav"));
	CHECK(render(client, 15000) == played);
}

TEST_CASE("a job announces job.started before its progress and its end", "[integration]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "take.wav", 480);
	Song song;
	song.addEvent(song.addClip(song.addMedia(dir.path() / "take.wav")), 0, 0, 480);

	// A small backup can end before the command that started it returns; job.started still comes first.
	for (int i = 0; i < 20; ++i)
	{
		const RequestId request =
			song.client.send("project.backup", {{"folder", utf8(dir.path() / ("backup " + std::to_string(i)))}});
		std::vector<Message> messages;
		uint64_t job = 0;
		bool finished = false;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (!finished && std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<Message> message = song.client.wait(std::chrono::milliseconds(100));
			if (!message)
				continue;
			messages.push_back(*message);
			if (const auto* result = std::get_if<Result>(&*message); result != nullptr && result->request == request)
			{
				REQUIRE(result->ok());
				job = result->value.at("job").at("id").get<uint64_t>();
			}
			for (const Message& earlier : messages)
				if (const auto* event = std::get_if<Event>(&earlier); job != 0 && event != nullptr &&
					event->name == "job.finished" && event->data.at("job").at("id") == job)
					finished = true;
		}
		REQUIRE(finished);

		std::vector<std::string> names;
		for (const Message& message : messages)
		{
			const auto* event = std::get_if<Event>(&message);
			if (event == nullptr || event->name.rfind("job.", 0) != 0)
				continue;
			const Json& data = event->data;
			const Json id = event->name == "job.progress" ? data.at("job") : data.at("job").at("id");
			if (id == job)
				names.push_back(event->name);
			if (event->name != "job.progress")
				CHECK(validate(data.at("job"), Jobs::schema(), "job").empty());
		}
		REQUIRE(!names.empty());
		CHECK(names.front() == "job.started");
		CHECK(names.back() == "job.finished");
	}
}

TEST_CASE("a job held at its first progress keeps no command or event waiting", "[integration]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "take.wav", 480000); // 10 s
	Song song;
	song.addEvent(song.addClip(song.addMedia(dir.path() / "take.wav")), 0, 0, 4800);

	// Engine::setJobProgressHook runs on the job's thread after its job.progress went out, outside every lock: a
	// command that sends events runs meanwhile, and the job is still at its first progress.
	{
		test::HeldJob held(song.engine, "project.backup");
		// One HeldJob per engine at a time: a second would replace the first one's hook and unhook it when it goes.
		// Refused before the job starts, it leaves the first one's hook in place, so the job is held (#1323).
		CHECK_THROWS_AS(test::HeldJob(song.engine, "media.locate"), std::logic_error);
		const uint64_t job = run(song.client, "project.backup", {{"folder", utf8(dir.path() / "backup")}})
								 .at("job")
								 .at("id")
								 .get<uint64_t>();
		REQUIRE(held.waitUntilHeld());
		CHECK(held.held());
		CHECK(held.job() == job);
		run(song.client, "track.add", {{"type", "audio"}});
		const Json running = run(song.client, "job.get", {{"job", job}}).at("job");
		CHECK(running.at("state") == "running");
		CHECK(running.at("progress").get<double>() < 0.01);

		// Only the first job of the kind is held: another one runs through meanwhile.
		CHECK(backup(song.client, {{"folder", utf8(dir.path() / "next")}}).at("missing").empty());

		CHECK(held.held());

		// Released, the HeldJob holds the job no longer, and says so on a second release.
		CHECK(held.release());
		CHECK(!held.held());
		CHECK(!held.waitUntilHeld(std::chrono::milliseconds(0)));
		CHECK(!held.release());
		CHECK(waitForJob(song.client, job).at("state") == "done");
		CHECK(held.job() == job);
		CHECK_THROWS_AS(test::HeldJob(song.engine, "media.locate"), std::logic_error);
	}

	// A HeldJob that goes while it holds its job, as when a REQUIRE fails meanwhile, lets the job go on: held for
	// longer than waitForJob waits, the job ends only if it does.
	uint64_t dropped = 0;
	{
		test::HeldJob held(song.engine, "project.backup", std::chrono::minutes(2));
		dropped = run(song.client, "project.backup", {{"folder", utf8(dir.path() / "dropped")}})
					  .at("job")
					  .at("id")
					  .get<uint64_t>();
		REQUIRE(held.waitUntilHeld());
	}
	CHECK(waitForJob(song.client, dropped).at("state") == "done");
}

TEST_CASE("a job whose hold lapsed runs free, and its HeldJob tells", "[integration]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "take.wav", 480000); // 10 s, so the backup sends several progress events
	Song song;
	song.addEvent(song.addClip(song.addMedia(dir.path() / "take.wav")), 0, 0, 4800);

	// Its hold lapses at once: the job goes on and is held at none of its later progress events, so the HeldJob held
	// it once among several progress events. The HeldJob no longer says it holds the job, and release says that it
	// didn't, so that a test sees that the job may have gone on before what it did meanwhile.
	test::HeldJob held(song.engine, "project.backup", std::chrono::milliseconds(0));
	std::vector<Json> progress;
	const uint64_t job = run(song.client, "project.backup", {{"folder", utf8(dir.path() / "backup")}})
							 .at("job")
							 .at("id")
							 .get<uint64_t>();
	CHECK(waitForJob(song.client, job, &progress).at("state") == "done");
	CHECK(progress.size() > 1);
	CHECK(held.job() == job);
	CHECK(held.holds() == 1);
	CHECK(!held.held());
	CHECK(!held.waitUntilHeld(std::chrono::milliseconds(0)));
	CHECK(!held.release());
}

TEST_CASE("a HeldJob released before its job got there holds none, and its release tells", "[integration]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "take.wav", 48000);
	Song song;
	song.addEvent(song.addClip(song.addMedia(dir.path() / "take.wav")), 0, 0, 4800);

	// No job got to its first progress yet, so release says that none was held all along (#1323).
	test::HeldJob held(song.engine, "project.backup");
	CHECK(!held.release());
	const uint64_t job = run(song.client, "project.backup", {{"folder", utf8(dir.path() / "backup")}})
							 .at("job")
							 .at("id")
							 .get<uint64_t>();
	CHECK(waitForJob(song.client, job).at("state") == "done");
	CHECK(held.holds() == 0);
	CHECK(held.job() == 0);
	CHECK(!held.waitUntilHeld(std::chrono::milliseconds(0)));
}

// whileHeld checks that its hold didn't lapse before the test released the job, since what the test did meanwhile may
// have come after the job went on (#1323). A hold that lapses while the test works fails the test, also while the job
// still runs (#1430): during keeps the job at its next job.progress, which it gets to only once the hold lapsed, for a
// moment, and returns once the job is there, so that only whileHeld's lapse check fails, not its check that the job
// still runs.
TEST_CASE("whileHeld fails a test whose hold lapsed", "[integration][!shouldfail]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "take.wav", 480000); // 10 s, so the backup sends several progress events
	Song song;
	song.addEvent(song.addClip(song.addMedia(dir.path() / "take.wav")), 0, 0, 4800);
	whileHeld(
		song.engine, song.client, "project.backup", {{"folder", utf8(dir.path() / "backup")}},
		[&song](uint64_t job)
		{
			// Replaces the HeldJob's hook, which holds the job at its first job.progress until the hold lapses.
			auto there = std::make_shared<std::promise<void>>();
			auto once = std::make_shared<std::atomic<bool>>(false);
			const std::future<void> arrived = there->get_future();
			song.engine.setJobProgressHook(
				[job, there, once](uint64_t progressed, const std::string& /*kind*/)
				{
					if (progressed != job || once->exchange(true))
						return;
					there->set_value();
					std::this_thread::sleep_for(std::chrono::seconds(2));
				});
			REQUIRE(arrived.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
		},
		nullptr, std::chrono::milliseconds(200));
}

TEST_CASE("a HeldJob holds the first jobs of a kind, each once, and lets the later ones run", "[integration]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "take.wav", 480000); // 10 s, so the backups send several progress events
	Song song;
	song.addEvent(song.addClip(song.addMedia(dir.path() / "take.wav")), 0, 0, 4800);
	const auto start = [&song, &dir](const std::string& folder)
	{
		return run(song.client, "project.backup", {{"folder", utf8(dir.path() / folder)}})
			.at("job")
			.at("id")
			.get<uint64_t>();
	};

	// Two jobs held (#1339): while only the first is there, the HeldJob doesn't say it holds them.
	{
		test::HeldJob held(song.engine, "project.backup", std::chrono::minutes(1), 2);
		const uint64_t first = start("first");
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (held.holds() == 0 && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		REQUIRE(held.holds() == 1);
		CHECK(held.job() == first);
		CHECK(!held.held());
		CHECK(!held.waitUntilHeld(std::chrono::milliseconds(0)));

		// Once both are there, it holds both, one hold each.
		const uint64_t second = start("second");
		REQUIRE(held.waitUntilHeld());
		CHECK(held.held());
		CHECK(held.holds() == 2);
		CHECK(held.job() == first);
		for (const uint64_t job : {first, second})
		{
			const Json running = run(song.client, "job.get", {{"job", job}}).at("job");
			CHECK(running.at("state") == "running");
			CHECK(running.at("progress").get<double>() < 0.01);
		}

		// A third job of the kind runs through meanwhile.
		CHECK(backup(song.client, {{"folder", utf8(dir.path() / "third")}}).at("missing").empty());
		CHECK(held.holds() == 2);
		CHECK(held.held());

		// One release lets both go.
		CHECK(held.release());
		CHECK(!held.held());
		CHECK(waitForJob(song.client, first).at("state") == "done");
		CHECK(waitForJob(song.client, second).at("state") == "done");
		CHECK(held.holds() == 2);
	}

	// One hold time for all, and a hold that lapsed counts for all: once the first job's lapsed, the HeldJob holds
	// neither, though it held the second job too, once.
	test::HeldJob held(song.engine, "project.backup", std::chrono::milliseconds(0), 2);
	const uint64_t first = start("lapsed-first");
	CHECK(waitForJob(song.client, first).at("state") == "done");
	CHECK(held.holds() == 1);
	std::vector<Json> progress;
	const uint64_t second = start("lapsed-second");
	CHECK(waitForJob(song.client, second, &progress).at("state") == "done");
	CHECK(progress.size() > 1);
	CHECK(held.holds() == 2);
	CHECK(held.job() == first);
	CHECK(!held.held());
	CHECK(!held.waitUntilHeld(std::chrono::milliseconds(0)));
	CHECK(!held.release());
}

TEST_CASE("a backup is opened when it's done only if the project didn't change meanwhile", "[integration]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "take.wav", 480000); // 10 s, so the backup takes a moment
	Song song;
	run(song.client, "project.set", {{"name", "Song"}});
	song.addEvent(song.addClip(song.addMedia(dir.path() / "take.wav")), 0, 0, 4800);

	// Without activate, the project stays open.
	const Json kept = backup(song.client, {{"folder", utf8(dir.path() / "kept")}});
	CHECK(kept.at("activated") == false);
	CHECK(kept.at("activationError").is_null());
	CHECK(run(song.client, "project.location").at("file").is_null());

	// Unchanged, the backup takes the project's place.
	const Json opened = backup(song.client, {{"folder", utf8(dir.path() / "opened")}, {"activate", true}});
	CHECK(opened.at("activated") == true);
	CHECK(opened.at("activationError").is_null());
	CHECK(run(song.client, "project.location").at("file") == opened.at("file"));
	CHECK(run(song.client, "history.get").at("steps").empty());

	// An edit while the backup runs stays, with its undo history; the result says why the backup wasn't opened. The
	// job is held at its first progress until the edit ran, so that it can't ask to open the backup first (#1154).
	const uint64_t revision = run(song.client, "project.revision").at("revision").get<uint64_t>();
	const Json finished = whileHeld(song.engine, song.client, "project.backup",
		{{"folder", utf8(dir.path() / "edited")}, {"activate", true}},
		[&song](uint64_t /*job*/) { run(song.client, "project.set", {{"name", "Edited"}}); });
	REQUIRE(finished.at("state") == "done");
	CHECK(finished.at("result").at("activated") == false);
	CHECK_THAT(finished.at("result").at("activationError").get<std::string>(), ContainsSubstring("changed"));
	CHECK(fs::exists(fs::u8path(finished.at("result").at("file").get<std::string>())));
	CHECK(run(song.client, "project.get").at("name") == "Edited");
	CHECK(run(song.client, "project.location").at("file") == opened.at("file"));
	CHECK(run(song.client, "history.get").at("steps").size() == 1);
	CHECK(run(song.client, "project.revision").at("revision").get<uint64_t>() > revision);

	// project.load with an old revision fails and changes nothing.
	CHECK_THAT(reject(song.client, "project.load", {{"path", opened.at("file")}, {"revision", revision}}),
		ContainsSubstring("changed"));
	CHECK(run(song.client, "project.get").at("name") == "Edited");
}

TEST_CASE("a backup that opens itself during a recording leaves the project and the take as they are (#3323)",
	"[integration]")
{
	const test::TempDir dir;
	// The take of a recording goes into the settings folder's Recordings until the project is saved.
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "settings.set", {{"key", "audio.autoMonitoring"}, {"value", "manual"}});
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 10}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	run(client, "channel.set", {{"channel", added.at("channel").at("id")}, {"recordEnable", true}});

	// The recording runs while the backup is copied and ends, and a recording doesn't change the project's revision:
	// the backup would take the project's place, and the running take would be lost.
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 4800}});
	const Json finished = backup(client, {{"folder", utf8(dir.path() / "backup")}, {"activate", true}});
	CHECK(finished.at("activated") == false);
	CHECK_THAT(finished.at("activationError").get<std::string>(), ContainsSubstring("recording"));
	// The backup stays where it is, the project stays open and empty, and the recording goes on.
	CHECK(fs::is_regular_file(fs::u8path(finished.at("file").get<std::string>())));
	CHECK(run(client, "project.location").at("file").is_null());
	CHECK(run(client, "project.get").at("media").empty());
	CHECK(run(client, "transport.get").at("recording") == true);

	// The take lands in the project that stayed open.
	run(client, "audio.render", {{"frames", 4800}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}}); // the input still on its way
	REQUIRE(test::waitForEvent(client, "recording.added").has_value());
	const Json project = run(client, "project.get");
	REQUIRE(project.at("media").size() == 1);
	CHECK(project.at("audioEvents").size() == 1);
	CHECK(fs::is_regular_file(fs::u8path(project.at("media").at(0).at("path").get<std::string>())));
}

TEST_CASE("a folder that a running job writes into takes no other backup", "[integration][slow]")
{
	const test::TempDir dir;
	const fs::path big = dir.path() / "big.wav";
	writeNoise(big, int64_t{48000} * 30, 2, 1, SampleFormat::Float32); // 11.5 MB
	Song song;
	for (int i = 0; i < 8; ++i)
		song.addEvent(song.addClip(song.addMedia(big)), 0, 0, 1000);

	// The others run while it is held at its first progress, so that it can't end first (#1154).
	const fs::path folder = dir.path() / "backup";
	const Json finished = whileHeld(song.engine, song.client, "project.backup", {{"folder", utf8(folder)}},
		[&](uint64_t job)
		{
			for (const fs::path& other : {folder, folder / "inner", dir.path()})
				CHECK_THAT(
					reject(song.client, "project.backup", {{"folder", utf8(other)}}), ContainsSubstring("running job"));
			run(song.client, "job.cancel", {{"job", job}});
		});
	CHECK(finished.at("state") == "cancelled");
	CHECK(!fs::exists(folder));
	// Once the job has ended, only the usual checks apply.
	CHECK_THAT(reject(song.client, "project.backup", {{"folder", utf8(dir.path())}}), ContainsSubstring("empty"));
}

TEST_CASE("a free file's name differs from the names in the folder in more than case", "[unit]")
{
	const test::TempDir dir;
	std::ofstream(dir.path() / "A.wav") << "there";
	std::ofstream(dir.path() / "a-3.WAV") << "there";
	CHECK(createFreeFile(dir.path(), "a.wav").filename() == "a-2.wav");
	CHECK(createFreeFile(dir.path(), "a.wav").filename() == "a-4.wav");
	CHECK(bytesOf(dir.path() / "A.wav") == "there");
	CHECK_THROWS_AS(createFreeFile(dir.path() / "missing", "a.wav"), std::runtime_error); // no listing, no file
}

TEST_CASE("free files for several tracks come from one listing of the folder", "[unit]")
{
	const test::TempDir dir;
	std::ofstream(dir.path() / "A.wav") << "there";
	std::set<std::string> taken = takenNames(dir.path());
	CHECK(taken == std::set<std::string>{"a.wav"});
	CHECK(createFreeFile(dir.path(), "a.wav", taken).filename() == "a-2.wav");
	CHECK(createFreeFile(dir.path(), "a.wav", taken).filename() == "a-3.wav");
	// A file made after the listing is still found by the create.
	std::ofstream(dir.path() / "b.wav") << "there";
	CHECK(createFreeFile(dir.path(), "b.wav", taken).filename() == "b-2.wav");
	CHECK(bytesOf(dir.path() / "b.wav") == "there");
	CHECK(takenNames(dir.path() / "missing").empty());
}

#ifdef _WIN32
TEST_CASE("a file whose name isn't valid UTF-16 doesn't keep free files from being made", "[unit]")
{
	// NTFS allows an unpaired surrogate, which can't be converted to UTF-8.
	const test::TempDir dir;
	const fs::path odd = dir.path() / std::wstring(L"\xD800.wav");
	std::ofstream(odd) << "there";
	REQUIRE(fs::exists(odd));
	std::ofstream(dir.path() / "a.wav") << "there";
	CHECK(takenNames(dir.path()) == std::set<std::string>{"a.wav"});
	CHECK(createFreeFile(dir.path(), "a.wav").filename() == "a-2.wav");
}
#endif

TEST_CASE("files made at the same time get names of their own", "[integration]")
{
	const test::TempDir dir;
	const fs::path folder = dir.path() / "folder";
	fs::create_directories(folder);
	std::ofstream(folder / "a.wav") << "there";
	CHECK(createFreeFile(folder, "a.wav") == folder / "a-2.wav");
	CHECK(createFreeFile(folder, "a.wav") == folder / "a-3.wav");
	CHECK(createFreeFile(folder, "b.wav") == folder / "b.wav");
	CHECK(bytesOf(folder / "a.wav") == "there");
	CHECK(bytesOf(folder / "a-2.wav").empty());

	// Two copies of files with the same name, made by jobs that run at once.
	writeNoise(dir.path() / "one" / "take.wav", 480000, 2, 1);
	writeNoise(dir.path() / "two" / "take.wav", 480000, 2, 2);
	Song song;
	const fs::path project = dir.path() / "project";
	fs::create_directories(project);
	run(song.client, "project.save", {{"path", utf8(project / "Song.dawproject")}, {"embedMedia", false}});
	std::vector<uint64_t> jobs;
	for (const char* from : {"one", "two"})
		jobs.push_back(run(song.client, "media.add", {{"path", utf8(dir.path() / from / "take.wav")}, {"copy", true}})
				.at("job")
				.at("id")
				.get<uint64_t>());
	std::set<std::string> copies;
	for (const uint64_t job : jobs)
	{
		const Json finished = waitForJob(song.client, job);
		REQUIRE(finished.at("state") == "done");
		const Json& copy = finished.at("result").at("copied").at(0);
		copies.insert(copy.at("to").get<std::string>());
		CHECK(sameFiles(fs::u8path(copy.at("to").get<std::string>()), fs::u8path(copy.at("from").get<std::string>())));
	}
	CHECK(
		copies == std::set<std::string>{utf8(project / "Audio" / "take.wav"), utf8(project / "Audio" / "take-2.wav")});
}

TEST_CASE("a copy whose media file changed meanwhile isn't used", "[integration]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "library" / "take.wav", 480000);
	writeNoise(dir.path() / "library" / "other.wav", 4800, 2, 2);
	Song song;
	const fs::path project = dir.path() / "project";
	fs::create_directories(project);
	run(song.client, "project.save", {{"path", utf8(project / "Song.dawproject")}, {"embedMedia", false}});
	const ObjectId media = song.addMedia(dir.path() / "library" / "take.wav");

	// Relinked by hand while the job copies, held at its first progress (#1154): the hand-made link stays, and the
	// copy goes.
	const Json finished = whileHeld(song.engine, song.client, "media.prepareArchive", Json::object(),
		[&](uint64_t /*job*/)
		{
			run(song.client, "media.relink",
				{{"files", Json::array({{{"media", media}, {"path", utf8(dir.path() / "library" / "other.wav")}}})}});
		});
	REQUIRE(finished.at("state") == "done");
	CHECK(finished.at("result").at("copied").empty());
	CHECK(finished.at("result").at("changed") == Json::array({media}));
	CHECK(run(song.client, "project.get").at("media")[0].at("path") == utf8(dir.path() / "library" / "other.wav"));
	CHECK(filesIn(project / "Audio").empty());
}

TEST_CASE("copies go into the folder of the file that the project was saved as while they ran (#2001)", "[integration]")
{
	const test::TempDir dir;
	const fs::path first = dir.path() / "first";
	const fs::path second = dir.path() / "second";
	fs::create_directories(first);
	fs::create_directories(second);

	SECTION("media.prepareArchive")
	{
		writeNoise(dir.path() / "library" / "take.wav", 4800);
		Song song;
		const ObjectId media = song.addMedia(dir.path() / "library" / "take.wav");
		run(song.client, "project.save", {{"path", utf8(first / "Song.dawproject")}, {"embedMedia", false}});
		const Json finished = whileHeld(song.engine, song.client, "media.prepareArchive", Json::object(),
			[&](uint64_t /*job*/)
			{ run(song.client, "project.save", {{"path", utf8(second / "Song.dawproject")}, {"embedMedia", false}}); });
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("copied") ==
			Json::array({{{"media", media}, {"from", utf8(dir.path() / "library" / "take.wav")},
				{"to", utf8(second / "Audio" / "take.wav")}}}));
		CHECK(run(song.client, "project.get").at("media")[0].at("path") == utf8(second / "Audio" / "take.wav"));
		CHECK(filesIn(first / "Audio").empty());
	}
	SECTION("the first save's copies, which a save meanwhile leaves to them")
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
		Client client(engine);
		const fs::path recording = dir.path() / "settings" / "Recordings" / "take.wav";
		writeNoise(recording, 4800);
		const ObjectId media = idOf(run(client, "media.add", {{"path", utf8(recording)}}), "media");
		const Json finished = whileHeld(engine, client, "project.save",
			{{"path", utf8(first / "Song.dawproject")}, {"embedMedia", false}},
			[&](uint64_t /*job*/)
			{
				CHECK(run(client, "project.save", {{"path", utf8(second / "Song.dawproject")}, {"embedMedia", false}})
						.at("job")
						.is_null());
			});
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("copied") ==
			Json::array({{{"media", media}, {"from", utf8(recording)}, {"to", utf8(second / "Audio" / "take.wav")}}}));
		CHECK(run(client, "project.get").at("media")[0].at("path") == utf8(second / "Audio" / "take.wav"));
		CHECK(filesIn(first / "Audio").empty());
	}
}

TEST_CASE("media files can be pointed at other files", "[integration]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "a.wav", 4800);
	fs::copy_file(dir.path() / "a.wav", dir.path() / "b.wav");
	WriteOptions other;
	other.sampleRate = 44100.0;
	writeNoise(dir.path() / "44k.wav", 4800, other, 3);
	Song song;
	const ObjectId media = song.addMedia(dir.path() / "a.wav");

	const Json relinked = run(song.client, "media.relink",
		{{"files", Json::array({{{"media", media}, {"path", utf8(dir.path() / "b.wav")}}})}});
	CHECK(relinked == Json{{"relinked", Json::array({media})}, {"skipped", Json::array()}});
	CHECK(run(song.client, "project.get").at("media")[0].at("path") == utf8(dir.path() / "b.wav"));
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Relink media files");

	// With from, only if the media file still points there.
	CHECK(run(song.client, "media.relink",
			  {{"files",
				  Json::array(
					  {{{"media", media}, {"from", utf8(dir.path() / "a.wav")}, {"path", utf8(dir.path() / "a.wav")}},
						  {{"media", 999}, {"from", "x"}, {"path", "y"}}})}}) ==
		Json{{"relinked", Json::array()}, {"skipped", Json::array({media, 999})}});
	CHECK_THAT(reject(song.client, "media.relink",
				   {{"files", Json::array({{{"media", media}, {"path", utf8(dir.path() / "44k.wav")}}})}}),
		ContainsSubstring("44100 Hz"));
	CHECK_THAT(reject(song.client, "media.relink", {{"files", Json::array({{{"media", 999}, {"path", "y"}}})}}),
		ContainsSubstring("999"));
	CHECK(run(song.client, "project.get").at("media")[0].at("path") == utf8(dir.path() / "b.wav"));
}

TEST_CASE("a save that fails leaves no file behind", "[integration]")
{
	const test::TempDir dir;
	Song song;
	// Embedding a media file that can't be read, here a folder, fails after the file was begun. One that isn't there
	// is referred to by its path (#1567).
	fs::create_directories(dir.path() / "folder.wav");
	run(song.client, "media.add",
		{{"path", utf8(dir.path() / "folder.wav")}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 10}});
	const fs::path file = dir.path() / "Song.dawproject";
	reject(song.client, "project.save", {{"path", utf8(file)}});
	CHECK(filesIn(dir.path()).empty());
}

TEST_CASE("minimized files at another sample rate play sample for sample the same", "[integration]")
{
	const test::TempDir dir;
	const fs::path take = dir.path() / "take.wav";
	WriteOptions options;
	options.sampleRate = 44100.0;
	writeNoise(take, 441000, options, 5); // 10 s at 44.1 kHz, in a 48 kHz project
	Song song;
	REQUIRE(run(song.client, "project.get").at("sampleRate") == 48000.0);
	const ObjectId clip = song.addClip(song.addMedia(take));
	// Ranges that don't start on the resampling grid (147 frames of 44.1 kHz are 160 of 48 kHz) unless moved there.
	song.addEvent(clip, 0, 50000, 20000);
	song.addEvent(clip, 30000, 200000, 20000);
	const int64_t frames = 60000;
	const std::vector<std::vector<float>> played = render(song.client, frames);

	const Json result = backup(song.client, {{"folder", utf8(dir.path() / "backup")}, {"minimize", true}});
	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", result.at("file").get<std::string>()}});
	const Json events = run(client, "project.get").at("audioEvents");
	REQUIRE(events.size() == 2);
	CHECK((50000 - events[0].at("offset").get<int64_t>()) % 147 == 0);
	CHECK((200000 - events[1].at("offset").get<int64_t>()) % 147 == 0);
	CHECK(framesOf(utf8(dir.path() / "backup" / "Audio" / "take.wav")) < 441000);
	CHECK(render(client, frames) == played);
}

TEST_CASE("minimizing copies 32-bit integer, 64-bit float and Broadcast Wave files whole", "[integration]")
{
	const test::TempDir dir;
	writeNoise(dir.path() / "int32.wav", 96000, 2, 1, SampleFormat::Int32);
	writeNoise(dir.path() / "float64.wav", 96000, 2, 4, SampleFormat::Float64);
	WriteOptions broadcast;
	broadcast.broadcast = BroadcastInfo{};
	broadcast.broadcast->description = "Take 1";
	broadcast.broadcast->timeReference = uint64_t{48000} * 3600;
	writeNoise(dir.path() / "bwf.wav", 96000, broadcast, 2);
	writeNoise(dir.path() / "plain.wav", 96000, 2, 3);
	Song song;
	for (const char* name : {"int32.wav", "float64.wav", "bwf.wav", "plain.wav"})
		song.addEvent(song.addClip(song.addMedia(dir.path() / name)), 0, 50000, 1000);

	const fs::path folder = dir.path() / "backup";
	const Json result = backup(song.client, {{"folder", utf8(folder)}, {"minimize", true}, {"handles", 0.01}});
	CHECK(sameFiles(folder / "Audio" / "int32.wav", dir.path() / "int32.wav"));
	CHECK(sameFiles(folder / "Audio" / "float64.wav", dir.path() / "float64.wav"));
	CHECK(sameFiles(folder / "Audio" / "bwf.wav", dir.path() / "bwf.wav"));
	CHECK(framesOf(utf8(folder / "Audio" / "plain.wav")) == 1960);
	Engine engine;
	Client client(engine);
	run(client, "project.load", {{"path", result.at("file").get<std::string>()}});
	const Json events = run(client, "project.get").at("audioEvents");
	REQUIRE(events.size() == 4);
	CHECK(events[0].at("offset") == 50000);
	CHECK(events[1].at("offset") == 50000);
	CHECK(events[2].at("offset") == 50000);
	CHECK(events[3].at("offset") == 480);
}

TEST_CASE("a file being backed up can be replaced and deleted meanwhile, on Windows too", "[integration]")
{
	// The backup reads media files in chunks on the job thread and reports progress after each chunk, and
	// Engine::setJobProgressHook runs on that thread after the progress went out, outside every lock: the hook
	// replaces or deletes the file being read exactly while one chunk is copied and the next isn't read yet, so the
	// test needs no sleeps and no timing (#963). On Windows this takes opening the files as the readers open them,
	// sharing deletion; the backup reads the old file to its end either way.
	constexpr size_t chunk = size_t{1} << 20; // the backup's copy chunk; progress follows each chunk

	// Whether the copy in the backup folder got its first chunk, which the hook waits for. fs::file_size asks
	// fresh, where a directory_entry's cached size stays 0 while the backup writes. chunk needs no capture: a
	// constexpr the lambda reads as the constant it is (clang warns on capturing one).
	const auto copyStarted = [](const fs::path& folder)
	{
		std::error_code error;
		const auto size = fs::file_size(folder / "Audio" / "take.wav", error);
		return !error && size >= chunk;
	};

	struct Hook
	{
		bool fired = false;
		std::string problem;
	};

	{
		const test::TempDir dir;
		Song song;
		const fs::path media = dir.path() / "take.wav";
		writeNoise(media, 800000, 1, 7); // about 2.4 MB as 24 bits: at least two copy chunks
		song.addMedia(media);
		const std::string before = bytesOf(media);
		const fs::path folder = dir.path() / "replaced";
		const fs::path aside = dir.path() / "aside.wav";
		const auto hook = std::make_shared<Hook>();
		song.engine.setJobProgressHook(
			[hook, media, folder, aside, copyStarted](uint64_t, const std::string& kind)
			{
				if (hook->fired || kind != "project.backup" || !copyStarted(folder))
					return;
				std::error_code error;
				// Moving the file being read aside works while its handles share deletion; the new file then takes its
				// name, and the backup reads the moved file to its end.
				fs::rename(media, aside, error);
				if (error)
				{
					hook->problem = "rename: " + error.message();
					return;
				}
				hook->fired = true;
				writeNoise(media, 1000, 1, 8); // other content under the old name
				fs::remove(aside, error);      // the file the backup reads on
				if (error)
					hook->problem = "remove: " + error.message();
			});
		const Json result = backup(song.client, {{"folder", utf8(folder)}});
		song.engine.setJobProgressHook({});
		CHECK(hook->problem.empty());
		REQUIRE(hook->fired);
		CHECK(result.at("missing").empty());
		CHECK(bytesOf(folder / "Audio" / "take.wav") == before);
	}
	{
		const test::TempDir dir;
		Song song;
		const fs::path media = dir.path() / "take.wav";
		writeNoise(media, 800000, 1, 9);
		song.addMedia(media);
		const std::string before = bytesOf(media);
		const fs::path folder = dir.path() / "deleted";
		const auto hook = std::make_shared<Hook>();
		song.engine.setJobProgressHook(
			[hook, media, folder, copyStarted](uint64_t, const std::string& kind)
			{
				if (hook->fired || kind != "project.backup" || !copyStarted(folder))
					return;
				std::error_code error;
				fs::remove(media, error);
				if (error)
					hook->problem = "remove: " + error.message();
				else
					hook->fired = true;
			});
		const Json result = backup(song.client, {{"folder", utf8(folder)}});
		song.engine.setJobProgressHook({});
		CHECK(hook->problem.empty());
		REQUIRE(hook->fired);
		CHECK(result.at("missing").empty());
		CHECK(bytesOf(folder / "Audio" / "take.wav") == before);
		CHECK(!fs::exists(media));
	}
}
