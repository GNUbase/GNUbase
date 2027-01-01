// SPDX-License-Identifier: GPL-3.0-or-later
// A project and its folder (#2882, #2924, docs/features/project-files.md): project files that refer to the media in the
// project folder instead of having copies of them, and projects made in a folder before they are saved.
#include "engine/dawproject/dawproject.h"
#include "engine/engine.h"
#include "platform/audio/device.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
namespace test = gnubase::test;
namespace fs = std::filesystem;
using Catch::Matchers::ContainsSubstring;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string utf8(const fs::path& path)
	{
		return path.u8string();
	}

	bool modified(Client& client)
	{
		return run(client, "project.revision").at("modified").get<bool>();
	}

	std::string mediaPath(Client& client)
	{
		return run(client, "project.get").at("media").at(0).at("path").get<std::string>();
	}

	// The id of the clip that plays the file.
	Json clipOf(Client& client, const fs::path& file)
	{
		INFO(utf8(file));
		const Json pool = run(client, "pool.get");
		Json found;
		for (const Json& clip : pool.at("clips"))
			if (clip.at("path") == utf8(file))
				found = clip.at("id");
		REQUIRE(!found.is_null());
		return found;
	}

	// Half a second of mono audio.
	void writeTone(const fs::path& file)
	{
		fs::create_directories(file.parent_path());
		test::writeWav(file, {std::vector<float>(24000, 0.25F), 1, 48000});
	}

	// Moves a folder of the project that was just closed. Windows renames no folder with an open file in it: the engine
	// can still read one just after project.new, and so can the system, such as a virus scanner with a file just
	// written. A file that the engine keeps open fails the test.
	void moveFolder(const fs::path& folder, const fs::path& moved)
	{
		const auto deadline = std::chrono::steady_clock::now() + test::g_waitTimeout;
		std::error_code error;
		fs::rename(folder, moved, error);
		while (error && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			fs::rename(folder, moved, error);
		}
		INFO(utf8(folder) << ": " << error.message());
		REQUIRE(!error);
	}

	// Adds the file to the project with an audio track that plays it; returns the track.
	ObjectId play(Client& client, const fs::path& file)
	{
		const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
		const Json media = run(client, "media.add", {{"path", utf8(file)}}).at("media");
		const Json clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip");
		run(client, "audioEvent.add", {{"track", track.at("id")}, {"clip", clip.at("id")}, {"position", 0}});
		return track.at("id").get<ObjectId>();
	}

	void finish(Client& client, const Json& started) // the job
	{
		REQUIRE(started.at("job").is_object());
		REQUIRE(test::waitForJob(client, started.at("job").at("id").get<uint64_t>()).at("state") == "done");
	}
}

TEST_CASE("a project saved without its media is small, and moves with its folder", "[integration]")
{
	const test::TempDir dir;
	const fs::path folder = dir.path() / "Song";
	writeTone(folder / "Audio" / "take.wav");
	std::ofstream(folder / "cover.png") << "a picture";
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const ObjectId track = play(client, folder / "Audio" / "take.wav");
	run(client, "track.set", {{"track", track}, {"picture", utf8(folder / "cover.png")}});
	run(client, "project.save", {{"path", utf8(folder / "Song.dawproject")}, {"embedMedia", false}});
	finish(client, run(client, "track.freeze", {{"tracks", {track}}, {"tail", 0}})); // into the project folder
	run(client, "project.save", {{"embedMedia", false}});
	CHECK(fs::file_size(folder / "Song.dawproject") < fs::file_size(folder / "Audio" / "take.wav"));
	CHECK(!dawProjectEmbedsMedia(utf8(folder / "Song.dawproject")));

	run(client, "project.new");
	const fs::path moved = dir.path() / "Moved";
	moveFolder(folder, moved);
	run(client, "project.load", {{"path", utf8(moved / "Song.dawproject")}});
	const Json project = run(client, "project.get");
	const fs::path freeze = fs::u8path(project.at("tracks").at(0).at("frozen").at("path").get<std::string>());
	CHECK(project.at("media").at(0).at("path") == utf8(moved / "Audio" / "take.wav"));
	CHECK(freeze.parent_path() == moved / "Freeze");
	CHECK(fs::exists(freeze));
	CHECK(project.at("tracks").at(0).at("picture") == utf8(moved / "cover.png"));
	const Json pool = run(client, "pool.get");
	CHECK(pool.at("missingFiles") == 0);
	CHECK(pool.at("externalFiles") == 0);
	CHECK(!fs::exists(moved / "Song media"));

	// A file with its media still opens as before, and a preview that Close Project saves leaves them in it.
	run(client, "project.save");
	REQUIRE(dawProjectEmbedsMedia(utf8(moved / "Song.dawproject")));
	run(client, "settings.set", {{"key", "project.createPreviewWhenClosing"}, {"value", true}});
	CHECK(run(client, "project.close").at("previewSaved") == true);
	CHECK(dawProjectEmbedsMedia(utf8(moved / "Song.dawproject")));
	run(client, "project.load", {{"path", utf8(moved / "Song.dawproject")}});
	CHECK(fs::exists(moved / "Song media"));
	CHECK(run(client, "pool.get").at("missingFiles") == 0);
}

TEST_CASE("the first save refers to the copies of the recordings, also without a second save", "[integration]")
{
	const test::TempDir dir;
	const fs::path recording = dir.path() / "settings" / "Recordings" / "take.wav";
	const fs::path file = dir.path() / "Song" / "Song.dawproject";
	const fs::path copy = dir.path() / "Song" / "Audio" / "take.wav";
	fs::create_directories(file.parent_path());
	writeTone(recording);
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const ObjectId track = play(client, recording);
	finish(client, run(client, "track.freeze", {{"tracks", {track}}, {"tail", 0}}));
	const Json save = {{"path", utf8(file)}, {"embedMedia", false}};

	SECTION("and the project counts as saved")
	{
		finish(client, run(client, "project.save", save));
		CHECK(mediaPath(client) == utf8(copy));
		CHECK(!modified(client));
		CHECK(run(client, "project.newFiles").at("files").empty()); // the saved file refers to the copy
	}
	SECTION("and closing without saving gives a copy that was renamed since its saved name back")
	{
		finish(client, run(client, "project.save", save));
		const Json clip = run(client, "project.get").at("clips").at(0).at("id");
		run(client, "clip.set", {{"clip", clip}, {"name", "Vocals"}});
		CHECK(mediaPath(client) == utf8(copy.parent_path() / "Vocals.wav"));
		CHECK(!fs::exists(copy));
	}
	SECTION("with an edit while they are made, which stays unsaved")
	{
		test::HeldJob held(engine, "project.save");
		const Json saved = run(client, "project.save", save);
		REQUIRE(held.waitUntilHeld());
		run(client, "track.add", {{"type", "midi"}});
		REQUIRE(held.release());
		finish(client, saved);
		CHECK(modified(client));
	}
	SECTION("when the project closes while they are made")
	{
		test::HeldJob held(engine, "project.save");
		const Json saved = run(client, "project.save", save);
		REQUIRE(held.waitUntilHeld());
		run(client, "project.new");
		REQUIRE(held.release());
		finish(client, saved);
	}
	SECTION("but a later save is left alone")
	{
		test::HeldJob held(engine, "project.save");
		const Json saved = run(client, "project.save", save);
		REQUIRE(held.waitUntilHeld());
		run(client, "track.add", {{"type", "midi"}});
		run(client, "project.save", {{"embedMedia", false}});
		REQUIRE(held.release());
		finish(client, saved);
		CHECK(!modified(client));
		run(client, "project.load", {{"path", utf8(file)}});
		CHECK(run(client, "project.get").at("tracks").size() == 2); // what the later save wrote
		CHECK(mediaPath(client) == utf8(copy));
		return;
	}
	run(client, "project.load", {{"path", utf8(file)}});
	const Json tracks = run(client, "project.get").at("tracks");
	REQUIRE(tracks.size() == 1);
	const fs::path freeze = fs::u8path(tracks.at(0).at("frozen").at("path").get<std::string>());
	CHECK(freeze.parent_path() == dir.path() / "Song" / "Freeze");
	CHECK(fs::exists(freeze));
	CHECK(mediaPath(client) == utf8(copy));
	CHECK(fs::exists(copy));
}

TEST_CASE("files that a saved version refers to aren't deleted with an unfreeze or a cleanup", "[integration]")
{
	const test::TempDir dir;
	const fs::path folder = dir.path() / "Song";
	writeTone(folder / "Song media" / "take.wav");
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const ObjectId track = play(client, folder / "Song media" / "take.wav");
	run(client, "project.save", {{"path", utf8(folder / "Song.dawproject")}, {"embedMedia", false}});
	finish(client, run(client, "track.freeze", {{"tracks", {track}}, {"tail", 0}}));
	run(client, "project.save", {{"embedMedia", false}});
	const fs::path freeze =
		fs::u8path(run(client, "project.get").at("tracks").at(0).at("frozen").at("path").get<std::string>());
	run(client, "track.unfreeze", {{"tracks", {track}}, {"deleteFiles", true}});

	SECTION("the project file as it was saved last")
	{
		run(client, "project.new");
		CHECK(fs::exists(freeze));
	}
	SECTION("an earlier version of the project")
	{
		run(client, "project.saveNewVersion", {{"embedMedia", false}});
		run(client, "track.remove", {{"track", track}});
		run(client, "pool.removeUnused");
		run(client, "project.save", {{"path", utf8(folder / "Song.dawproject")}, {"embedMedia", false}});
		run(client, "project.load", {{"path", utf8(folder / "Song.dawproject")}});
		CHECK(run(client, "media.cleanup").at("files").empty()); // Song-01 plays the file
		fs::remove(folder / "Song-01.dawproject");
		CHECK(run(client, "media.cleanup").at("files").at(0) == utf8(folder / "Song media" / "take.wav"));
	}
	SECTION("the project's file, whatever its extension is")
	{
		run(client, "history.undo");
		run(client, "project.save", {{"path", utf8(folder / "Song.project")}, {"embedMedia", false}});
		run(client, "history.redo");
		fs::remove(folder / "Song.dawproject");
		run(client, "project.new");
		CHECK(fs::exists(freeze));
	}
	SECTION("the original after Save As into another folder")
	{
		const fs::path other = dir.path() / "Other" / "Song.dawproject";
		fs::create_directories(other.parent_path());
		run(client, "project.save", {{"path", utf8(other)}, {"embedMedia", false}});
		run(client, "project.new");
		CHECK(fs::exists(freeze));
		run(client, "project.load", {{"path", utf8(folder / "Song.dawproject")}});
		CHECK(run(client, "project.get").at("tracks").at(0).at("frozen").at("path") == utf8(freeze));
	}
	SECTION("the original that plays a file extracted from it")
	{
		run(client, "history.undo");
		run(client, "project.save");
		run(client, "project.load", {{"path", utf8(folder / "Song.dawproject")}});
		run(client, "project.save", {{"embedMedia", false}});
		const Json loaded = run(client, "project.get").at("tracks").at(0);
		const fs::path extracted = fs::u8path(loaded.at("frozen").at("path").get<std::string>());
		REQUIRE(extracted.parent_path().parent_path() == folder / "Song media");
		const fs::path other = dir.path() / "Other" / "Song.dawproject";
		fs::create_directories(other.parent_path());
		run(client, "track.unfreeze", {{"tracks", {loaded.at("id")}}, {"deleteFiles", true}});
		run(client, "project.save", {{"path", utf8(other)}, {"embedMedia", false}});
		run(client, "project.new");
		CHECK(fs::exists(extracted));
	}
	SECTION("none any more")
	{
		run(client, "project.save", {{"embedMedia", false}});
		run(client, "project.new");
		CHECK(!fs::exists(freeze));
	}
}

TEST_CASE("a project made in a folder records and imports into it before it is saved", "[integration]")
{
	const test::TempDir dir;
	const fs::path folder = dir.path() / "Song";
	writeTone(dir.path() / "elsewhere" / "kick.wav");
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"blockSize", 64}, {"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 440.0}}}}}});
	run(client, "project.new", {{"folder", utf8(folder)}});
	const Json location = run(client, "project.location");
	CHECK(location.at("file").is_null());
	CHECK(location.at("folder") == utf8(folder));
	CHECK(location.at("mediaFolder") == utf8(folder / "Audio"));
	CHECK(fs::is_directory(folder));

	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	run(client, "channel.set", {{"channel", added.at("channel").at("id")}, {"recordEnable", true}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 640}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(test::waitForEvent(client, "recording.added"));
	const fs::path take = fs::u8path(mediaPath(client));
	CHECK(take.parent_path() == folder / "Audio");
	const Json import = run(client, "audioFile.import",
		{{"files", Json::array({utf8(dir.path() / "elsewhere" / "kick.wav")})}, {"copy", true}});
	const Json imported = test::waitForJob(client, import.at("job").at("id").get<uint64_t>());
	REQUIRE(imported.at("state") == "done");
	finish(client, imported.at("result"));
	const fs::path kick = folder / "Audio" / "kick.wav";
	CHECK(fs::exists(kick));

	SECTION("saved, its folder can move")
	{
		CHECK(run(client, "project.save", {{"path", utf8(folder / "Song.dawproject")}, {"embedMedia", false}})
				.at("job")
				.is_null());
		run(client, "project.new");
		moveFolder(folder, dir.path() / "Moved");
		run(client, "project.load", {{"path", utf8(dir.path() / "Moved" / "Song.dawproject")}});
		const Json pool = run(client, "pool.get");
		CHECK(pool.at("missingFiles") == 0);
		CHECK(pool.at("externalFiles") == 0);
	}
	SECTION("saved elsewhere, its media go along")
	{
		const fs::path other = dir.path() / "Other";
		fs::create_directories(other);
		finish(client, run(client, "project.save", {{"path", utf8(other / "Song.dawproject")}, {"embedMedia", false}}));
		CHECK(mediaPath(client) == utf8(other / "Audio" / take.filename()));
		CHECK(run(client, "pool.get").at("externalFiles") == 0);
	}
	SECTION("saved in it and then elsewhere, its media stay where they are")
	{
		const Json first =
			run(client, "project.save", {{"path", utf8(folder / "Song.dawproject")}, {"embedMedia", false}});
		CHECK(first.at("job").is_null());
		const fs::path other = dir.path() / "Other";
		fs::create_directories(other);
		const Json second =
			run(client, "project.save", {{"path", utf8(other / "Song.dawproject")}, {"embedMedia", false}});
		CHECK(second.at("job").is_null());
		CHECK(mediaPath(client) == utf8(take));
		CHECK(!fs::exists(other / "Audio"));
	}
	SECTION("saved in a folder inside it, its media go there")
	{
		const fs::path mix = folder / "Mix";
		fs::create_directories(mix);
		finish(client, run(client, "project.save", {{"path", utf8(mix / "Mix.dawproject")}, {"embedMedia", false}}));
		CHECK(mediaPath(client) == utf8(mix / "Audio" / take.filename()));
		CHECK(run(client, "project.save", {{"embedMedia", false}}).at("job").is_null());
		run(client, "project.new");
		moveFolder(mix, dir.path() / "Moved");
		run(client, "project.load", {{"path", utf8(dir.path() / "Moved" / "Mix.dawproject")}});
		const Json pool = run(client, "pool.get");
		CHECK(pool.at("missingFiles") == 0);
		CHECK(pool.at("externalFiles") == 0);
	}
	SECTION("a renamed clip renames its take, which closing deletes under its new name if asked to")
	{
		test::settlePeaks(client);
		const Json clip = clipOf(client, take);
		run(client, "clip.set", {{"clip", clip}, {"name", "Vocals"}});
		const fs::path renamed = folder / "Audio" / "Vocals.wav";
		CHECK(clipOf(client, renamed) == clip);
		CHECK(fs::exists(renamed));
		CHECK(!fs::exists(take));
		run(client, "history.undo");
		CHECK(fs::exists(take));
		CHECK(!fs::exists(renamed));
		run(client, "history.redo");
		CHECK(fs::exists(renamed));

		const Json files = run(client, "project.newFiles").at("files");
		CHECK(files == Json::array({utf8(renamed), utf8(kick)}));
		CHECK(run(client, "project.close", {{"deleteNewFiles", true}}).at("deleted") == files);
		CHECK(!fs::exists(renamed));
		CHECK(!fs::exists(take));
	}
	SECTION("Empty Trash deletes a take in the Trash")
	{
		test::settlePeaks(client);
		const Json clip = clipOf(client, take);
		run(client, "pool.trash", {{"clips", {clip}}, {"withEvents", true}});
		const Json emptied = run(client, "media.emptyTrash");
		CHECK(emptied.at("clips") == Json::array({clip}));
		CHECK(emptied.at("files") == Json::array({utf8(take)}));
		CHECK(!fs::exists(take));
		CHECK(fs::exists(kick));
		CHECK(run(client, "project.newFiles").at("files") == Json::array({utf8(kick)}));
	}
	SECTION("closed without saving, it deletes only the files made for it, if asked to")
	{
		writeTone(folder / "Audio" / "mine.wav"); // the user's
		play(client, folder / "Audio" / "mine.wav");
		const Json files = run(client, "project.newFiles").at("files");
		CHECK(files.size() == 2);
		SECTION("it isn't")
		{
			CHECK(run(client, "project.close").at("deleted").empty());
			CHECK(fs::exists(take));
		}
		SECTION("it is")
		{
			CHECK(run(client, "project.close", {{"deleteNewFiles", true}}).at("deleted") == files);
			CHECK(!fs::exists(take));
			CHECK(!fs::exists(kick));
		}
		CHECK(fs::exists(folder / "Audio" / "mine.wav"));
		CHECK(run(client, "project.location").at("folder").is_null());
	}
}

TEST_CASE(
	"a save without the media copies a track preset's samples, which a cleanup elsewhere removes", "[integration]")
{
	const test::TempDir dir;
	writeTone(dir.path() / "kick.wav");
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const Json media = run(client, "media.add", {{"path", utf8(dir.path() / "kick.wav")}}).at("media");
	const Json clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip");
	const Json sampler = run(client, "sampler.create", {{"clip", clip.at("id")}, {"name", "Kick"}});
	run(client, "track.savePreset", {{"tracks", {sampler.at("track").at("id")}}, {"name", "Kick"}});
	run(client, "project.new");
	run(client, "track.addFromPreset", {{"name", "Kick"}});
	const fs::path sample = fs::u8path(mediaPath(client));
	CHECK_THAT(utf8(sample), ContainsSubstring("Kick media"));

	fs::path file = dir.path() / "Song" / "Song.dawproject";
	fs::create_directories(file.parent_path());
	if (GENERATE(false, true)) // Save New Version, of a file with the sample in it
	{
		CHECK(run(client, "project.save", {{"path", utf8(file)}}).at("job").is_null());
		CHECK(mediaPath(client) == utf8(sample));
		const Json saved = run(client, "project.saveNewVersion", {{"embedMedia", false}});
		file = fs::u8path(saved.at("file").get<std::string>());
		finish(client, saved);
	}
	else
	{
		finish(client, run(client, "project.save", {{"path", utf8(file)}, {"embedMedia", false}}));
	}
	CHECK(mediaPath(client) == utf8(dir.path() / "Song" / "Audio" / "kick.wav"));
	CHECK(!modified(client));

	run(client, "project.new");
	test::settlePeaks(client);
	run(client, "media.cleanup", {{"files", run(client, "media.cleanup").at("files")}});
	CHECK(!fs::exists(sample));
	run(client, "project.load", {{"path", utf8(file)}});
	CHECK(run(client, "pool.get").at("missingFiles") == 0);
}

TEST_CASE("a project isn't made in a folder that can't be made", "[integration]")
{
	const test::TempDir dir;
	std::ofstream(dir.path() / "file") << "x";
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "track.add", {{"type", "midi"}});
	const Result result = client.call("project.new", {{"folder", utf8(dir.path() / "file" / "Song")}});
	REQUIRE(!result.ok());
	CHECK_THAT(result.error, ContainsSubstring("can't be made"));
	CHECK(run(client, "project.get").at("tracks").size() == 1);
}
