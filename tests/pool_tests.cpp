// SPDX-License-Identifier: GPL-3.0-or-later
// The pool (#93, docs/features/pool.md): pool.get lists the clips with their use and status, folders organize them,
// and the media commands remove unused and missing files, find moved files again and conform files to the project's
// sample rate.
#include "engine/audiofile/audiofile.h"
#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <pugixml.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <share.h>
#endif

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

	void writeFile(const fs::path& path, int64_t frames, int channels = 2, double sampleRate = 48000.0)
	{
		fs::create_directories(path.parent_path());
		WriteOptions options;
		options.sampleFormat = SampleFormat::Float32;
		options.sampleRate = sampleRate;
		options.channels = channels;
		const auto writer = AudioFileWriter::create(utf8(path), options);
		const std::vector<float> samples(static_cast<size_t>(frames) * static_cast<size_t>(channels), 0.25f);
		writer->write(samples.data(), static_cast<size_t>(frames));
		writer->close();
	}

	Json byId(const Json& list, const Json& id)
	{
		for (const Json& item : list)
			if (item.at("id") == id)
				return item;
		FAIL_CHECK("no " << id);
		return {};
	}

	// An engine with a saved project, whose media folder is project/Audio.
	struct SavedProject
	{
		test::TempDir dir;
		Engine engine;
		Client client{engine};
		fs::path folder = dir.path() / "project";
		fs::path media = folder / "Audio";
		fs::path library = dir.path() / "library";
		fs::path file = folder / "Song.dawproject";

		SavedProject()
		{
			fs::create_directories(folder);
			save();
		}

		void save() { run(client, "project.save", {{"path", utf8(file)}, {"embedMedia", false}}); }

		// Adds a file as media file and clip; returns the clip's id.
		uint64_t clip(const fs::path& path)
		{
			const Json added = run(client, "media.add", {{"path", utf8(path)}}).at("media");
			return run(client, "clip.add", {{"media", added.at("id")}}).at("clip").at("id").get<uint64_t>();
		}

		void settle() { gnubase::test::settlePeaks(client); }

		uint64_t mediaOf(uint64_t clip)
		{
			return byId(run(client, "project.get").at("clips"), clip).at("media").get<uint64_t>();
		}

		fs::path pathOf(uint64_t clip)
		{
			return fs::u8path(byId(run(client, "pool.get").at("clips"), clip).at("path").get<std::string>());
		}

		Json event(const Json& id) { return byId(run(client, "project.get").at("audioEvents"), id); }

		// Loads the saved project again, e.g. after files moved while it was closed.
		void reopen()
		{
			run(client, "project.new");
			run(client, "project.load", {{"path", utf8(file)}});
		}
	};

	int64_t framesOf(const fs::path& file)
	{
		return AudioFileReader::open(utf8(file))->info().frames;
	}

	// The WAV files in folder. The peak files that the peak worker writes next to them whenever it gets to them, and
	// the temporary files it writes them through, don't count.
	size_t filesIn(const fs::path& folder)
	{
		size_t count = 0;
		for (const auto& entry : fs::directory_iterator(folder))
			count += entry.is_regular_file() && entry.path().extension() == ".wav" ? 1 : 0;
		return count;
	}

	// Runs a command that starts a job (media.locate, media.conform), waits for the job and returns its result; the
	// job must succeed.
	Json runJob(Client& client, const std::string& command, Json parameters = Json::object(),
		std::vector<Json>* progress = nullptr)
	{
		const Json started = run(client, command, std::move(parameters)).at("job");
		CHECK(started.at("kind") == command);
		const Json finished = test::waitForJob(client, started.at("id").get<uint64_t>(), progress);
		INFO(finished.dump());
		REQUIRE(finished.at("state") == "done");
		return finished.at("result");
	}

	// Empty files for media.locate to look through: count folders in folder with count files each.
	void fillFolder(const fs::path& folder, int count)
	{
		for (int i = 0; i < count; ++i)
		{
			const fs::path inside = folder / ("folder" + std::to_string(i));
			fs::create_directories(inside);
			for (int j = 0; j < count; ++j)
				std::ofstream(inside / ("take" + std::to_string(j) + ".wav")).put('x');
		}
	}

	// Starts a job with the command, cancels it while it is held at its first progress, so that it can't end first
	// (#1079), and returns the job once it ended.
	Json cancelJob(SavedProject& song, const std::string& command, Json parameters = Json::object())
	{
		return test::whileHeld(song.engine, song.client, command, std::move(parameters),
			[&song](uint64_t job)
			{
				const Json cancelling = run(song.client, "job.cancel", {{"job", job}});
				CHECK(cancelling.at("job").at("state") == "running"); // still, as it is held
			});
	}

	size_t steps(Client& client)
	{
		return run(client, "history.get").at("steps").size();
	}
}

TEST_CASE("poolFolderOutside: the Audio folder, folders inside an excluded one, missing folders and loops", "[unit]")
{
	Project project;
	project.poolFolders[1] = {1, "Drums", 0};
	project.poolFolders[2] = {2, "Kicks", 1};
	project.poolFolders[3] = {3, "Loop A", 4};
	project.poolFolders[4] = {4, "Loop B", 3};
	project.poolFolders[5] = {5, "Lost", 99};
	project.poolFolders[6] = {6, "Self", 6};
	CHECK(poolFolderOutside(project, 0, 1));
	CHECK(poolFolderOutside(project, 1, 2));
	CHECK(poolFolderOutside(project, 2, 0));
	CHECK(poolFolderOutside(project, 2, 6));
	CHECK_FALSE(poolFolderOutside(project, 1, 1));  // the excluded folder itself
	CHECK_FALSE(poolFolderOutside(project, 2, 1));  // inside it
	CHECK_FALSE(poolFolderOutside(project, 99, 0)); // not there
	CHECK_FALSE(poolFolderOutside(project, 5, 0));  // inside one that isn't there
	CHECK_FALSE(poolFolderOutside(project, 3, 0));  // in a loop
	CHECK_FALSE(poolFolderOutside(project, 6, 0));  // inside itself
}

TEST_CASE("a project whose pool folders point nowhere or loop loads with each loop broken once", "[integration]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	writeFile(dir.path() / "kick.wav", 480);
	const Json media = run(client, "media.add", {{"path", utf8(dir.path() / "kick.wav")}}).at("media");
	const auto clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip").at("id");

	// What a damaged project file holds: folder 9002 is in 9003 and 9003 in 9002, 9001 is in that loop without being
	// part of it, 9004 is inside itself, 9005 in a folder that isn't there, and the clip in another one.
	Json json = run(client, "project.get");
	json["poolFolders"] = Json::array({{{"id", 9001}, {"name", "C"}, {"parent", 9002}},
		{{"id", 9002}, {"name", "A"}, {"parent", 9003}}, {{"id", 9003}, {"name", "B"}, {"parent", 9002}},
		{{"id", 9004}, {"name", "D"}, {"parent", 9004}}, {{"id", 9005}, {"name", "E"}, {"parent", 9999}}});
	for (Json& item : json.at("clips"))
		if (item.at("id") == clip)
			item["folder"] = 9998;
	const Project project = projectFromJson(json);
	REQUIRE(project.poolFolders.size() == 5);
	CHECK(project.poolFolders.at(9002).parent == 0);    // the loop is broken at its first folder
	CHECK(project.poolFolders.at(9003).parent == 9002); // and the other stays inside it
	CHECK(project.poolFolders.at(9001).parent == 9002); // a folder inside the loop keeps its place
	CHECK(project.poolFolders.at(9004).parent == 0);
	CHECK(project.poolFolders.at(9005).parent == 0);
	CHECK(project.clips.at(clip.get<ObjectId>()).folder == 0);
	for (const auto& [id, folder] : project.poolFolders)
		CHECK(poolFolderOutside(project, folder.parent, id));
}

TEST_CASE("pool.get lists the clips with their use, status and info, and the pool's totals", "[integration]")
{
	SavedProject song;
	writeFile(song.media / "kick.wav", 4800, 1);
	writeFile(song.library / "loop.wav", 9600, 2, 44100.0);
	writeFile(song.library / "gone.wav", 100);
	const uint64_t kick = song.clip(song.media / "kick.wav");
	const uint64_t loop = song.clip(song.library / "loop.wav");
	const uint64_t gone = song.clip(song.library / "gone.wav");
	const auto track = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id");
	run(song.client, "audioEvent.add", {{"track", track}, {"clip", kick}, {"position", 0}});
	run(song.client, "audioEvent.add", {{"track", track}, {"clip", kick}, {"position", 48000}});
	run(song.client, "audioEvent.add", {{"track", track}, {"clip", gone}, {"position", 96000}});
	song.settle();
	fs::remove(song.library / "gone.wav");

	const Json pool = run(song.client, "pool.get");
	CHECK(pool.at("folders").empty());
	REQUIRE(pool.at("clips").size() == 3);
	const Json kickClip = byId(pool.at("clips"), kick);
	CHECK(kickClip.at("name") == "kick");
	CHECK(kickClip.at("folder") == 0);
	CHECK(kickClip.at("used") == 2);
	CHECK(kickClip.at("missing") == false);
	CHECK(kickClip.at("external") == false);
	CHECK(kickClip.at("path") == utf8(song.media / "kick.wav"));
	CHECK(kickClip.at("sampleRate") == 48000.0);
	CHECK(kickClip.at("channels") == 1);
	CHECK(kickClip.at("length") == 4800);
	const Json loopClip = byId(pool.at("clips"), loop);
	CHECK(loopClip.at("used") == 0);
	CHECK(loopClip.at("external") == true);
	CHECK(loopClip.at("sampleRate") == 44100.0);
	const Json goneClip = byId(pool.at("clips"), gone);
	CHECK(goneClip.at("used") == 1);
	CHECK(goneClip.at("missing") == true);

	// The info line (reference manual p. 743): files, files in use, their size on disk and the external ones.
	CHECK(pool.at("audioFiles") == 3);
	CHECK(pool.at("usedFiles") == 2);
	CHECK(pool.at("missingFiles") == 1);
	CHECK(pool.at("externalFiles") == 2);
	CHECK(pool.at("missingExternalFiles") == 1); // gone.wav, which Prepare Archive can't copy
	CHECK(pool.at("totalSize") ==
		static_cast<int64_t>(fs::file_size(song.media / "kick.wav") + fs::file_size(song.library / "loop.wav")));

	// A missing file's media file is listed also once no clip uses it.
	CHECK(pool.at("missingMedia") == Json::array({song.mediaOf(gone)}));
	const uint64_t unused = run(song.client, "media.add",
		{{"path", utf8(song.library / "never.wav")}, {"sampleRate", 48000}, {"channels", 1}, {"length", 480}})
								.at("media")
								.at("id")
								.get<uint64_t>();
	CHECK(run(song.client, "pool.get").at("missingMedia") == Json::array({song.mediaOf(gone), unused}));
}

TEST_CASE("pool folders organize clips as undo steps and are kept in the project file", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "kick.wav", 480);
	writeFile(song.library / "snare.wav", 480);
	const uint64_t kick = song.clip(song.library / "kick.wav");
	const uint64_t snare = song.clip(song.library / "snare.wav");

	const Json drums = run(song.client, "poolFolder.add", {{"name", "Drums"}}).at("folder");
	CHECK(drums.at("parent") == 0);
	const Json kicks = run(song.client, "poolFolder.add", {{"name", "Kicks"}, {"parent", drums.at("id")}}).at("folder");
	CHECK(run(song.client, "poolFolder.add").at("folder").at("name") == "New Folder");
	CHECK_THAT(reject(song.client, "poolFolder.add", {{"parent", 999}}), ContainsSubstring("999"));

	// Clips move into folders and are renamed with clip.set.
	const Json moved =
		run(song.client, "clip.set", {{"clip", kick}, {"folder", kicks.at("id")}, {"name", "Big kick"}}).at("clip");
	CHECK(moved.at("folder") == kicks.at("id"));
	CHECK(moved.at("name") == "Big kick");
	run(song.client, "clip.set", {{"clip", snare}, {"folder", drums.at("id")}});
	CHECK_THAT(reject(song.client, "clip.set", {{"clip", snare}, {"folder", 999}}), ContainsSubstring("999"));
	CHECK_THAT(reject(song.client, "clip.set", {{"clip", snare}, {"name", ""}}), ContainsSubstring("name"));

	// A folder can't go into itself or a folder inside it.
	CHECK_THAT(reject(song.client, "poolFolder.set", {{"folder", drums.at("id")}, {"parent", kicks.at("id")}}),
		ContainsSubstring("inside"));
	CHECK_THAT(reject(song.client, "poolFolder.set", {{"folder", drums.at("id")}, {"parent", drums.at("id")}}),
		ContainsSubstring("inside"));
	run(song.client, "poolFolder.set", {{"folder", kicks.at("id")}, {"name", "Kick drums"}, {"parent", 0}});

	// Saved and loaded again, the folders and clips are where they were.
	song.save();
	run(song.client, "project.new");
	run(song.client, "project.load", {{"path", utf8(song.file)}});
	Json pool = run(song.client, "pool.get");
	REQUIRE(pool.at("folders").size() == 3);
	CHECK(byId(pool.at("folders"), kicks.at("id")).at("name") == "Kick drums");
	CHECK(byId(pool.at("folders"), kicks.at("id")).at("parent") == 0);
	CHECK(byId(pool.at("clips"), kick).at("folder") == kicks.at("id"));
	CHECK(byId(pool.at("clips"), kick).at("name") == "Big kick");
	CHECK(byId(pool.at("clips"), snare).at("folder") == drums.at("id"));

	// Removing a folder moves what is in it into its parent; undo brings it back.
	run(song.client, "poolFolder.set", {{"folder", kicks.at("id")}, {"parent", drums.at("id")}});
	run(song.client, "poolFolder.remove", {{"folder", drums.at("id")}});
	pool = run(song.client, "pool.get");
	CHECK(pool.at("folders").size() == 2);
	CHECK(byId(pool.at("folders"), kicks.at("id")).at("parent") == 0);
	CHECK(byId(pool.at("clips"), snare).at("folder") == 0);
	CHECK(byId(pool.at("clips"), kick).at("folder") == kicks.at("id"));
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Remove pool folder");
	run(song.client, "history.undo");
	pool = run(song.client, "pool.get");
	CHECK(pool.at("folders").size() == 3);
	CHECK(byId(pool.at("clips"), snare).at("folder") == drums.at("id"));
	CHECK(byId(pool.at("folders"), kicks.at("id")).at("parent") == drums.at("id"));
}

TEST_CASE("pool.removeUnused removes the clips that no event uses and the files that no clip uses", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "used.wav", 480);
	writeFile(song.library / "unused.wav", 480);
	const uint64_t used = song.clip(song.library / "used.wav");
	const uint64_t unused = song.clip(song.library / "unused.wav");
	// A second clip of the used file that no event plays.
	const uint64_t spare =
		run(song.client, "clip.add", {{"media", song.mediaOf(used)}}).at("clip").at("id").get<uint64_t>();
	const Json orphan = run(song.client, "media.add", {{"path", utf8(song.library / "unused.wav")}}).at("media");
	const auto track = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id");
	run(song.client, "audioEvent.add", {{"track", track}, {"clip", used}, {"position", 0}});
	const uint64_t unusedMedia = song.mediaOf(unused);

	const Json removed = run(song.client, "pool.removeUnused");
	CHECK(removed.at("clips") == Json::array({unused, spare}));
	CHECK(removed.at("media") == Json::array({unusedMedia, orphan.at("id")}));
	const Json project = run(song.client, "project.get");
	REQUIRE(project.at("clips").size() == 1);
	CHECK(project.at("clips")[0].at("id") == used);
	CHECK(project.at("media").size() == 1);
	CHECK(fs::exists(song.library / "unused.wav")); // removed from the pool, not from the disk

	// One undo step brings them all back.
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Remove unused media");
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get").at("clips").size() == 3);
	CHECK(run(song.client, "project.get").at("media").size() == 3);
}

TEST_CASE("pool.remove removes clips with the files no other clip uses, and folders, as one undo step", "[integration]")
{
	// #2885, reference manual pp. 746-747.
	SavedProject song;
	writeFile(song.library / "kick.wav", 480);
	writeFile(song.library / "snare.wav", 480);
	const uint64_t kick = song.clip(song.library / "kick.wav");
	const uint64_t snare = song.clip(song.library / "snare.wav");
	const uint64_t kickMedia = song.mediaOf(kick);
	const uint64_t snareMedia = song.mediaOf(snare);
	const uint64_t snareAgain =
		run(song.client, "clip.add", {{"media", snareMedia}}).at("clip").at("id").get<uint64_t>();
	const Json folder = run(song.client, "poolFolder.add", {{"name", "Drums"}}).at("folder").at("id");
	const Json inner = run(song.client, "poolFolder.add", {{"parent", folder}}).at("folder").at("id");
	run(song.client, "clip.set", {{"clip", snareAgain}, {"folder", inner}});
	const Json before = run(song.client, "project.get");
	const size_t undoSteps = steps(song.client);

	const Json removed =
		run(song.client, "pool.remove", {{"clips", {kick, snare, kick}}, {"folders", {folder, inner}}});
	CHECK(removed.at("clips") == Json::array({kick, snare}));
	CHECK(removed.at("media") == Json::array({kickMedia})); // the other clip still plays the snare's
	CHECK(removed.at("folders") == Json::array({folder, inner}));
	CHECK(removed.at("events").empty());
	const Json pool = run(song.client, "pool.get");
	REQUIRE(pool.at("clips").size() == 1);
	CHECK(pool.at("clips")[0].at("id") == snareAgain);
	CHECK(pool.at("clips")[0].at("folder") == 0); // out of the folders into the Audio folder
	CHECK(pool.at("folders").empty());
	CHECK(pool.at("audioFiles") == 1);
	CHECK(fs::exists(song.library / "kick.wav"));
	CHECK(steps(song.client) == undoSteps + 1);
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Remove from pool");
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get") == before);

	// All or nothing: an unknown clip or folder removes none of the others.
	CHECK_THAT(reject(song.client, "pool.remove", {{"clips", {kick, 9999}}}), ContainsSubstring("9999"));
	CHECK_THAT(reject(song.client, "pool.remove", {{"clips", {kick}}, {"folders", {0}}}), ContainsSubstring("folder"));
	CHECK(run(song.client, "project.get") == before);
}

TEST_CASE("pool.remove removes a used clip only with its events, in every track version", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "take.wav", 48000);
	writeFile(song.library / "next.wav", 48000);
	const uint64_t take = song.clip(song.library / "take.wav");
	const uint64_t next = song.clip(song.library / "next.wav");
	const Json track = run(song.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json from =
		run(song.client, "audioEvent.add", {{"track", track}, {"clip", take}, {"position", 0}}).at("event").at("id");
	const Json to = run(song.client, "audioEvent.add", {{"track", track}, {"clip", next}, {"position", 24000}})
						.at("event")
						.at("id");
	run(song.client, "crossfade.set", {{"from", from}, {"to", to}});
	run(song.client, "trackVersion.duplicate", {{"tracks", {track}}}); // the first version holds two events of its own
	const Json before = run(song.client, "project.get");
	REQUIRE(byId(run(song.client, "pool.get").at("clips"), take).at("audioEvents") == 2);

	CHECK_THAT(reject(song.client, "pool.remove", {{"clips", {take}}}), ContainsSubstring("\"take\" is used"));
	const Json removed = run(song.client, "pool.remove", {{"clips", {take}}, {"withEvents", true}});
	CHECK(removed.at("events").size() == 2);
	const Json project = run(song.client, "project.get");
	REQUIRE(project.at("audioEvents").size() == 1);
	CHECK(project.at("audioEvents")[0].at("crossfade").is_null());
	const Json pool = run(song.client, "pool.get");
	REQUIRE(pool.at("clips").size() == 1);
	CHECK(pool.at("clips")[0].at("audioEvents") == 2);
	// The first version's crossfade from its event that went is gone too.
	const Json versions = byId(project.at("tracks"), track).at("versions");
	run(song.client, "trackVersion.activate", {{"tracks", {track}}, {"version", versions.at(0).at("id")}});
	const Json first = run(song.client, "project.get").at("audioEvents");
	REQUIRE(first.size() == 1);
	CHECK(first[0].at("clip") == next);
	CHECK(first[0].at("crossfade").is_null());
	run(song.client, "history.undo");
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get") == before);
}

TEST_CASE("pool.remove refuses clips that locked events, sampler tracks and drum pads play", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "take.wav", 48000);
	writeFile(song.library / "free.wav", 48000);
	const uint64_t take = song.clip(song.library / "take.wav");
	const uint64_t free = song.clip(song.library / "free.wav");
	const auto refused = [&song, take, free]
	{ return reject(song.client, "pool.remove", {{"clips", {free, take}}, {"withEvents", true}}); };

	const Json track = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id");
	const Json event =
		run(song.client, "audioEvent.add", {{"track", track}, {"clip", take}, {"position", 0}}).at("event").at("id");
	run(song.client, "event.set", {{"events", {event}}, {"lock", true}});
	CHECK_THAT(refused(), ContainsSubstring("locked"));
	run(song.client, "event.set", {{"events", {event}}, {"lock", false}});
	const Json part = run(song.client, "event.toPart", {{"events", {event}}}).at("events").at(0);
	run(song.client, "event.set", {{"events", {part}}, {"lock", true}});
	CHECK_THAT(refused(), ContainsSubstring("locked"));
	run(song.client, "event.set", {{"events", {part}}, {"lock", false}});

	run(song.client, "sampler.create", {{"clip", take}, {"name", "Keys"}});
	CHECK_THAT(refused(), ContainsSubstring("\"take\" is played by sampler track \"Keys\""));
	run(song.client, "history.undo");
	const Json drums = run(song.client, "drum.create", {{"name", "Kit"}}).at("track").at("id");
	run(song.client, "drum.loadPad", {{"track", drums}, {"pad", 36}, {"clip", take}});
	CHECK_THAT(refused(), ContainsSubstring("\"take\" is played by drum track \"Kit\""));
	CHECK(run(song.client, "project.get").at("clips").size() == 2);

	run(song.client, "drum.resetPad", {{"track", drums}, {"pad", 36}});
	run(song.client, "pool.remove", {{"clips", {free, take}}, {"withEvents", true}});
	CHECK(run(song.client, "project.get").at("clips").empty());
}

TEST_CASE("pool.remove names the sampler track that plays a clip before events that play another", "[integration]")
{
	// withEvents removes the events but can't help with the sampler track (#2885).
	SavedProject song;
	writeFile(song.library / "kick.wav", 48000);
	writeFile(song.library / "snare.wav", 48000);
	const uint64_t kick = song.clip(song.library / "kick.wav");
	const uint64_t snare = song.clip(song.library / "snare.wav");
	REQUIRE(kick < snare);
	const Json track = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id");
	run(song.client, "audioEvent.add", {{"track", track}, {"clip", kick}, {"position", 0}});
	run(song.client, "sampler.create", {{"clip", snare}, {"name", "Keys"}});
	CHECK_THAT(reject(song.client, "pool.remove", {{"clips", {kick, snare}}}),
		ContainsSubstring("\"snare\" is played by sampler track \"Keys\""));
	CHECK(run(song.client, "project.get").at("clips").size() == 2);
}

TEST_CASE("media.cleanup looks in the media folder that a load of the project file extracts into", "[integration]")
{
	// Named after the file as its versions are (#798): Mix v2.1 media for a file Mix v2.1, not Mix v2 media, which is
	// Mix v2.dawproject's.
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	writeFile(dir.path() / "library" / "take.wav", 480);
	run(client, "media.add", {{"path", utf8(dir.path() / "library" / "take.wav")}});
	const fs::path file = dir.path() / "Mix v2.1";
	run(client, "project.save", {{"path", utf8(file)}});
	run(client, "project.load", {{"path", utf8(file)}}); // extracts it into Mix v2.1 media
	gnubase::test::settlePeaks(client);
	const fs::path left = dir.path() / "Mix v2.1 media" / "audio" / "2-take.wav";
	writeFile(left, 240);
	writeFile(dir.path() / "Mix v2 media" / "audio" / "take.wav", 240);
	std::vector<std::string> files;
	const Json result = run(client, "media.cleanup");
	for (const Json& path : result.at("files"))
		if (fs::u8path(path.get<std::string>()).extension() == ".wav")
			files.push_back(path.get<std::string>());
	CHECK(files == std::vector<std::string>{utf8(left)});
}

TEST_CASE(
	"media.cleanup removes the files of the media folders that neither the project nor its file uses", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const fs::path library = dir.path() / "library";
	const fs::path kit = dir.path() / "settings" / "Track Presets" / "Kit media";
	const fs::path song = dir.path() / "Song media" / "audio";
	const fs::path file = dir.path() / "Song.dawproject";
	writeFile(library / "take.wav", 480);
	writeFile(library / "old.wav", 480);
	run(client, "media.add", {{"path", utf8(library / "take.wav")}});
	run(client, "media.add", {{"path", utf8(library / "old.wav")}});
	run(client, "project.save", {{"path", utf8(file)}});
	run(client, "project.load", {{"path", utf8(file)}}); // extracts them into Song media
	// A track preset's file that a load took, one that an earlier version of the preset left, and one that an earlier
	// version of the project left in its media folder.
	writeFile(kit / "kick.wav", 480);
	writeFile(kit / "2-kick.wav", 240);
	writeFile(song / "2-take.wav", 240);
	run(client, "project.save", {{"path", utf8(file)}, {"embedMedia", false}});
	run(client, "media.add", {{"path", utf8(kit / "kick.wav")}});
	gnubase::test::settlePeaks(client);
	// The audio files that media.cleanup lists or removes, without the peak files that go with them.
	const auto audioFiles = [&client](Json parameters = Json::object())
	{
		const Json result = run(client, "media.cleanup", std::move(parameters));
		std::vector<std::string> files;
		for (const Json& path : result.at("files"))
			if (fs::u8path(path.get<std::string>()).extension() == ".wav")
				files.push_back(path.get<std::string>());
		std::sort(files.begin(), files.end());
		return files;
	};
	const auto sorted = [](std::vector<std::string> files)
	{
		std::sort(files.begin(), files.end());
		return files;
	};
	const Json listed = run(client, "media.cleanup");
	CHECK(audioFiles() == sorted({utf8(song / "2-take.wav"), utf8(kit / "2-kick.wav")}));
	CHECK(listed.at("size") == fs::file_size(song / "2-take.wav") + fs::file_size(kit / "2-kick.wav"));
	REQUIRE(listed.at("sizes").size() == listed.at("files").size());
	for (size_t i = 0; i < listed.at("files").size(); ++i) // each file's bytes, in the order of files
		CHECK(listed.at("sizes").at(i) == fs::file_size(fs::u8path(listed.at("files").at(i).get<std::string>())));
	CHECK(fs::exists(kit / "2-kick.wav")); // listing removes nothing

	// A media file that the project no longer has stays while the undo history has it, and then while the project
	// file refers to it.
	Json old;
	const Json project = run(client, "project.get");
	for (const Json& media : project.at("media"))
		if (fs::u8path(media.at("path").get<std::string>()).filename() == "old.wav")
			old = media;
	REQUIRE(old.at("path") == utf8(song / "old.wav"));
	run(client, "media.remove", {{"media", old.at("id")}});
	CHECK(audioFiles().size() == 2);
	run(client, "history.set", {{"maxSteps", 1}});
	run(client, "track.add", {{"type", "audio"}}); // the removal's step goes
	REQUIRE(steps(client) == 1);
	CHECK(audioFiles().size() == 2);
	// This save copies the preset's file into the project folder; the copies' undo step still has it.
	const Json saved = run(client, "project.save", {{"path", utf8(file)}, {"embedMedia", false}});
	REQUIRE(saved.at("job").is_object());
	REQUIRE(gnubase::test::waitForJob(client, saved.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const std::vector<std::string> left =
		sorted({utf8(song / "2-take.wav"), utf8(song / "old.wav"), utf8(kit / "2-kick.wav")});
	CHECK(audioFiles() == left);

	// files removes those of them that are unused, with their peak files; the others stay.
	CHECK(fs::exists(song / "old.wav.gbpeaks"));
	Json files = {utf8(song / "take.wav"), utf8(library / "take.wav")};
	for (const std::string& path : left)
		files.push_back(path);
	CHECK(audioFiles({{"files", files}}) == left);
	for (const std::string& path : left)
		CHECK(!fs::exists(fs::u8path(path)));
	CHECK(!fs::exists(song / "old.wav.gbpeaks"));
	CHECK(fs::exists(song / "take.wav"));
	CHECK(fs::exists(song / "take.wav.gbpeaks"));
	CHECK(fs::exists(kit / "kick.wav"));
	CHECK(fs::exists(library / "take.wav"));
	CHECK(run(client, "media.cleanup").at("files").empty());
}

namespace
{
	// The audio files that media.cleanup lists, without the peak files that go with them.
	std::vector<std::string> unusedAudio(Client& client)
	{
		const Json result = run(client, "media.cleanup");
		std::vector<std::string> files;
		for (const Json& path : result.at("files"))
			if (fs::u8path(path.get<std::string>()).extension() == ".wav")
				files.push_back(path.get<std::string>());
		std::sort(files.begin(), files.end());
		return files;
	}

	// Makes a folder the working folder while it lives.
	class WorkingFolder
	{
	public:
		explicit WorkingFolder(const fs::path& folder) { fs::current_path(folder); }
		WorkingFolder(const WorkingFolder&) = delete;
		WorkingFolder& operator=(const WorkingFolder&) = delete;
		WorkingFolder(WorkingFolder&&) = delete;
		WorkingFolder& operator=(WorkingFolder&&) = delete;
		~WorkingFolder()
		{
			std::error_code error;
			fs::current_path(m_previous, error);
		}

	private:
		fs::path m_previous = fs::current_path();
	};
}

TEST_CASE("media.cleanup keeps the files of media added by a path relative to the working folder", "[integration]")
{
	const test::TempDir dir;
	const WorkingFolder working(dir.path());
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const fs::path song = dir.path() / "Song media" / "audio";
	run(client, "project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	writeFile(song / "take.wav", 480);
	writeFile(song / "2-take.wav", 240);
	// Added after the save, so that only the project has it, by its path relative to the working folder.
	const Json added = run(client, "media.add", {{"path", "Song media/audio/take.wav"}}).at("media");
	REQUIRE(fs::u8path(added.at("path").get<std::string>()).is_relative());
	gnubase::test::settlePeaks(client);
	CHECK(unusedAudio(client) == std::vector<std::string>{utf8(song / "2-take.wav")});
	run(client, "media.cleanup", {{"files", {utf8(song / "take.wav"), utf8(song / "2-take.wav")}}});
	CHECK(fs::exists(song / "take.wav"));
	CHECK(!fs::exists(song / "2-take.wav"));
}

TEST_CASE("media.cleanup keeps a track preset's file that a project template refers to", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const fs::path kit = dir.path() / "settings" / "Track Presets" / "Kit media";
	writeFile(kit / "kick.wav", 480);
	writeFile(kit / "2-kick.wav", 240);
	run(client, "media.add", {{"path", utf8(kit / "kick.wav")}});
	const fs::path templateFile =
		fs::u8path(run(client, "project.saveTemplate", {{"name", "Drums"}}).at("file").get<std::string>());
	run(client, "project.new"); // another project, which has neither file
	CHECK(unusedAudio(client) == std::vector<std::string>{utf8(kit / "2-kick.wav")});
	fs::remove(templateFile);
	CHECK(unusedAudio(client) == std::vector<std::string>{utf8(kit / "2-kick.wav"), utf8(kit / "kick.wav")});
}

TEST_CASE("media.cleanup refuses while the project file can't be read, and every file stays", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const fs::path file = dir.path() / "Song.dawproject";
	const fs::path song = dir.path() / "Song media" / "audio";
	run(client, "project.save", {{"path", utf8(file)}});
	writeFile(song / "2-take.wav", 240);
	REQUIRE(unusedAudio(client) == std::vector<std::string>{utf8(song / "2-take.wav")});
	std::ofstream(file, std::ios::binary | std::ios::trunc) << "not a project";
	CHECK_THAT(reject(client, "media.cleanup", Json::object()), ContainsSubstring("can't tell which files"));
	CHECK_THAT(reject(client, "media.cleanup", {{"files", {utf8(song / "2-take.wav")}}}),
		ContainsSubstring("can't tell which files"));
	CHECK(fs::exists(song / "2-take.wav"));
}

TEST_CASE(
	"media.cleanup keeps a frozen track's freeze file, also while only an undo step has the track", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const fs::path file = dir.path() / "Song.dawproject";
	writeFile(dir.path() / "library" / "take.wav", 4800);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	run(client, "project.save", {{"path", utf8(file)}}); // a folder for the freeze file
	const Json media = run(client, "media.add", {{"path", utf8(dir.path() / "library" / "take.wav")}}).at("media");
	const Json clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip").at("id");
	const Json track =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"name", "Take"}}).at("track").at("id");
	run(client, "audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}});
	const Json job = test::waitForJob(
		client, run(client, "track.freeze", {{"tracks", {track}}, {"tail", 0}}).at("job").at("id").get<uint64_t>());
	REQUIRE(job.at("state") == "done");
	// Saved with the freeze file in it and loaded again, which extracts the freeze file into the media folder.
	run(client, "project.save");
	run(client, "project.load", {{"path", utf8(file)}});
	Json frozen;
	const Json loadedProject = run(client, "project.get");
	for (const Json& loaded : loadedProject.at("tracks"))
		if (loaded.at("name") == "Take")
			frozen = loaded;
	const fs::path freeze = fs::u8path(frozen.at("frozen").at("path").get<std::string>());
	REQUIRE(freeze.parent_path() == dir.path() / "Song media" / "freeze");
	gnubase::test::settlePeaks(client);
	CHECK(unusedAudio(client).empty());
	run(client, "track.unfreeze", {{"tracks", {frozen.at("id")}}});
	CHECK(unusedAudio(client).empty()); // the undo step has the frozen track
	run(client, "history.set", {{"maxSteps", 1}});
	run(client, "track.add", {{"type", "audio"}}); // the unfreeze's step goes
	REQUIRE(steps(client) == 1);
	// The project file has it only embedded, which doesn't keep the extracted file.
	CHECK(unusedAudio(client) == std::vector<std::string>{utf8(freeze)});
}

TEST_CASE("media.locate finds missing files in a folder by name and relinks them", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "kick.wav", 4800, 1);
	writeFile(song.library / "pad.wav", 9600, 2);
	writeFile(song.library / "here.wav", 480);
	const uint64_t kick = song.clip(song.library / "kick.wav");
	const uint64_t pad = song.clip(song.library / "pad.wav");
	const uint64_t here = song.clip(song.library / "here.wav");
	const auto track = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id");
	const auto event =
		run(song.client, "audioEvent.add", {{"track", track}, {"clip", kick}, {"position", 0}, {"offset", 100}})
			.at("event")
			.at("id");
	song.save();

	// The files move away while the project is closed: kick into a subfolder of the new place, with its name in
	// other letters, and pad as a file with another channel count, which doesn't fit the media file.
	const fs::path moved = song.dir.path() / "moved";
	fs::create_directories(moved / "drums");
	song.settle();
	fs::rename(song.library / "kick.wav", moved / "drums" / "KICK.wav");
	fs::remove(song.library / "pad.wav");
	writeFile(moved / "pad.wav", 9600, 1);
	run(song.client, "project.new");
	run(song.client, "project.load", {{"path", utf8(song.file)}});

	Json pool = run(song.client, "pool.get");
	CHECK(byId(pool.at("clips"), kick).at("missing") == true);
	CHECK(byId(pool.at("clips"), pad).at("missing") == true);
	CHECK(byId(pool.at("clips"), here).at("missing") == false);
	CHECK(pool.at("missingFiles") == 2);

	const Json located = runJob(song.client, "media.locate", {{"folder", utf8(moved)}});
	CHECK(located.at("relinked") == Json::array({song.mediaOf(kick)}));
	CHECK(located.at("missing") == Json::array({song.mediaOf(pad)}));
	CHECK(located.at("changed").empty());
	pool = run(song.client, "pool.get");
	const Json kickClip = byId(pool.at("clips"), kick);
	CHECK(kickClip.at("missing") == false);
	CHECK(fs::equivalent(fs::u8path(kickClip.at("path").get<std::string>()), moved / "drums" / "KICK.wav"));
	CHECK(byId(pool.at("clips"), pad).at("missing") == true);
	CHECK(pool.at("missingFiles") == 1);
	// The event plays the same section of the file as before.
	const Json playing = byId(run(song.client, "project.get").at("audioEvents"), event);
	CHECK(playing.at("offset") == 100);
	CHECK(playing.at("length") == 4700);

	// Saved again, the project keeps the new path.
	song.save();
	run(song.client, "project.new");
	run(song.client, "project.load", {{"path", utf8(song.file)}});
	CHECK(byId(run(song.client, "pool.get").at("clips"), kick).at("missing") == false);

	// Only the files given are looked for; relinking is one undo step.
	const fs::path other = song.dir.path() / "other";
	fs::create_directories(other);
	song.settle();
	fs::rename(moved / "drums" / "KICK.wav", other / "kick.wav");
	CHECK(byId(run(song.client, "pool.get").at("clips"), kick).at("missing") == true);
	CHECK(runJob(song.client, "media.locate", {{"folder", utf8(other)}, {"media", {song.mediaOf(pad)}}})
			.at("relinked")
			.empty());
	CHECK(runJob(song.client, "media.locate", {{"folder", utf8(other)}}).at("relinked").size() == 1);
	CHECK(byId(run(song.client, "pool.get").at("clips"), kick).at("missing") == false);
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Locate missing files");
	run(song.client, "history.undo");
	CHECK(byId(run(song.client, "pool.get").at("clips"), kick).at("missing") == true);

	CHECK_THAT(reject(song.client, "media.locate", {{"folder", utf8(song.dir.path() / "nowhere")}}),
		ContainsSubstring("nowhere"));
}

TEST_CASE("media.locate takes a file of the same length, the same spelling first, matching ASCII letters in any case",
	"[integration]")
{
	SavedProject song;
	const fs::path aerger = fs::u8path("\xC3\x84rger.wav"); // Ärger.wav
	const fs::path oel = fs::u8path("\xC3\x96l.wav");       // Öl.wav
	writeFile(song.library / "kick.wav", 4800, 1);
	writeFile(song.library / "snare.wav", 2400);
	writeFile(song.library / aerger, 480);
	writeFile(song.library / oel, 480);
	const uint64_t kick = song.mediaOf(song.clip(song.library / "kick.wav"));
	const uint64_t snare = song.mediaOf(song.clip(song.library / "snare.wav"));
	const uint64_t aergerMedia = song.mediaOf(song.clip(song.library / aerger));
	const uint64_t oelMedia = song.mediaOf(song.clip(song.library / oel));
	song.save();
	song.settle();
	fs::remove_all(song.library);

	// Three files named kick: one of another length with the same spelling, two that fit, one of them spelled
	// alike. Snare is there only with another length. Ärger is there with other ASCII letters in upper case, Öl
	// with a lower-case Ö, which isn't an ASCII letter.
	const fs::path moved = song.dir.path() / "moved";
	writeFile(moved / "a" / "kick.wav", 9600, 1);
	writeFile(moved / "b" / "KICK.wav", 4800, 1);
	writeFile(moved / "c" / "kick.wav", 4800, 1);
	writeFile(moved / "snare.wav", 4800);
	writeFile(moved / fs::u8path("\xC3\x84RGER.WAV"), 480);
	writeFile(moved / fs::u8path("\xC3\xB6l.wav"), 480);
	song.reopen();

	const Json located = runJob(song.client, "media.locate", {{"folder", utf8(moved)}});
	CHECK(located.at("relinked") == Json::array({kick, aergerMedia}));
	CHECK(located.at("missing") == Json::array({snare, oelMedia}));
	const Json media = run(song.client, "project.get").at("media");
	CHECK(fs::equivalent(fs::u8path(byId(media, kick).at("path").get<std::string>()), moved / "c" / "kick.wav"));
	CHECK(
		fs::u8path(byId(media, aergerMedia).at("path").get<std::string>()).filename().u8string() == "\xC3\x84RGER.WAV");

	// A media file given twice is looked for and relinked once.
	run(song.client, "history.undo");
	const Json twice = runJob(song.client, "media.locate", {{"folder", utf8(moved)}, {"media", {kick, kick}}});
	CHECK(twice.at("relinked") == Json::array({kick}));
	CHECK(twice.at("missing").empty());
}

TEST_CASE("media.locate takes a file within a millisecond of a length that another application's project.xml rounded",
	"[integration]")
{
	SavedProject song;
	writeFile(song.library / "take.wav", 4820, 1);
	writeFile(song.library / "far.wav", 4900, 1);
	const auto track = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id");
	for (const char* name : {"take.wav", "far.wav"})
		run(song.client, "audioEvent.add",
			{{"track", track}, {"clip", song.clip(song.library / name)}, {"position", 0}});
	song.save();
	song.settle();

	// Another application's file: no GNUbase entry, and durations with three decimals, so take's length reads as 4800
	// frames once the files are missing, 20 frames off, and far's as 4896.
	std::map<std::string, std::string> entries = gnubase::test::readZip(utf8(song.file));
	REQUIRE(entries.erase("gnubase.json") == 1);
	pugi::xml_document xml;
	REQUIRE(xml.load_string(entries.at("project.xml").c_str()));
	for (const pugi::xpath_node& audio : xml.select_nodes("//Audio"))
	{
		pugi::xml_attribute duration = audio.node().attribute("duration");
		duration.set_value(std::round(duration.as_double() * 1000.0) / 1000.0);
	}
	std::ostringstream written;
	xml.save(written);
	entries.at("project.xml") = written.str();
	gnubase::test::writeZip(utf8(song.file), entries);
	fs::remove_all(song.library);
	const fs::path moved = song.dir.path() / "moved";
	writeFile(moved / "take.wav", 4820, 1);
	// Closer in length, so it wins over the same spelling: the spelling decides only between files equally close.
	writeFile(moved / "near" / "TAKE.wav", 4810, 1);
	writeFile(moved / "far.wav", 4800, 1); // another take, 96 frames off: more than a millisecond
	song.reopen();

	const Json media = run(song.client, "project.get").at("media");
	REQUIRE(media.size() == 2);
	const auto named = [&media](const std::string& name)
	{
		const auto file = std::find_if(media.begin(), media.end(),
			[&name](const Json& item) { return fs::u8path(item.at("path").get<std::string>()).filename() == name; });
		REQUIRE(file != media.end());
		return *file;
	};
	CHECK(named("take.wav").at("length") == 4800);
	const Json located = runJob(song.client, "media.locate", {{"folder", utf8(moved)}});
	CHECK(located.at("relinked") == Json::array({named("take.wav").at("id")}));
	CHECK(located.at("missing") == Json::array({named("far.wav").at("id")}));
	const Json take = byId(run(song.client, "project.get").at("media"), named("take.wav").at("id"));
	CHECK(fs::equivalent(fs::u8path(take.at("path").get<std::string>()), moved / "near" / "TAKE.wav"));
	CHECK(fs::u8path(take.at("path").get<std::string>()).filename().u8string() == "TAKE.wav");
	// The media file takes its new file's length, not the rounded one, and undo gives the old one back (#506).
	CHECK(take.at("length") == 4810);
	run(song.client, "history.undo");
	CHECK(byId(run(song.client, "project.get").at("media"), take.at("id")).at("length") == 4800);

	// A file a few frames shorter than the rounded length: the event, which played up to that length, is trimmed to
	// the new end in the same undo step, so it stays within its clip and can still be changed.
	const auto takeEvent = [&song, &take]
	{
		const Json events = run(song.client, "project.get").at("audioEvents");
		const auto found = std::find_if(events.begin(), events.end(),
			[&song, &take](const Json& event)
			{
				return byId(run(song.client, "project.get").at("clips"), event.at("clip")).at("media") == take.at("id");
			});
		REQUIRE(found != events.end());
		return *found;
	};
	REQUIRE(takeEvent().at("length") == 4800);
	writeFile(moved / "short" / "take.wav", 4795, 1);
	CHECK(runJob(song.client, "media.locate", {{"folder", utf8(moved / "short")}}).at("relinked") ==
		Json::array({take.at("id")}));
	CHECK(byId(run(song.client, "project.get").at("media"), take.at("id")).at("length") == 4795);
	const Json trimmed = takeEvent();
	CHECK(trimmed.at("offset") == 0);
	CHECK(trimmed.at("length") == 4795);
	run(song.client, "audioEvent.set", {{"event", trimmed.at("id")}, {"volume", -3.0}});
	run(song.client, "history.undo");
	run(song.client, "history.undo");
	CHECK(byId(run(song.client, "project.get").at("media"), take.at("id")).at("length") == 4800);
	CHECK(takeEvent().at("length") == 4800);
}

TEST_CASE("media.removeMissing removes missing files with their clips and events", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "gone.wav", 480);
	writeFile(song.library / "here.wav", 480);
	const uint64_t gone = song.clip(song.library / "gone.wav");
	const uint64_t here = song.clip(song.library / "here.wav");
	const auto track = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id");
	run(song.client, "audioEvent.add", {{"track", track}, {"clip", gone}, {"position", 0}});
	run(song.client, "audioEvent.add", {{"track", track}, {"clip", here}, {"position", 48000}});
	const uint64_t goneMedia = song.mediaOf(gone);
	song.settle();
	fs::remove(song.library / "gone.wav");

	const Json removed = run(song.client, "media.removeMissing");
	CHECK(removed.at("media") == Json::array({goneMedia}));
	CHECK(removed.at("clips") == Json::array({gone}));
	CHECK(removed.at("events").size() == 1);
	const Json project = run(song.client, "project.get");
	CHECK(project.at("media").size() == 1);
	CHECK(project.at("clips").size() == 1);
	REQUIRE(project.at("audioEvents").size() == 1);
	CHECK(project.at("audioEvents")[0].at("clip") == here);
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Remove missing files");
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get").at("audioEvents").size() == 2);
}

TEST_CASE("media.removeMissing removes the crossfade from a missing file's event into the next one", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "gone.wav", 48000);
	writeFile(song.library / "here.wav", 48000);
	const uint64_t gone = song.clip(song.library / "gone.wav");
	const uint64_t here = song.clip(song.library / "here.wav");
	const auto track = run(song.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto from =
		run(song.client, "audioEvent.add", {{"track", track}, {"clip", gone}, {"position", 0}}).at("event").at("id");
	const auto to = run(song.client, "audioEvent.add", {{"track", track}, {"clip", here}, {"position", 24000}})
						.at("event")
						.at("id");
	run(song.client, "crossfade.set", {{"from", from}, {"to", to}});
	REQUIRE(song.event(to).at("crossfade").at("from") == from);
	song.settle();
	fs::remove(song.library / "gone.wav");

	const Json removed = run(song.client, "media.removeMissing");
	CHECK(removed.at("events") == Json::array({from}));
	const Json project = run(song.client, "project.get");
	REQUIRE(project.at("audioEvents").size() == 1);
	CHECK(project.at("audioEvents")[0].at("crossfade").is_null());
	CHECK(project.at("audioEvents")[0].at("length") == 48000);

	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get").at("audioEvents").size() == 2);
	CHECK(song.event(to).at("crossfade").at("from") == from);
}

TEST_CASE("media.conform converts files to the project's sample rate and keeps what events play", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "slow.wav", 44100, 2, 44100.0);
	writeFile(song.library / "fine.wav", 4800);
	const uint64_t slow = song.clip(song.library / "slow.wav");
	const uint64_t fine = song.clip(song.library / "fine.wav");
	run(song.client, "clip.setFades", {{"clip", slow}, {"fadeIn", {{"length", 4410}}}});
	run(song.client, "clip.setPitchSegments",
		{{"clip", slow},
			{"segments",
				{{{"start", 4410}, {"end", 8820}, {"pitch", 60}, {"curve", "0 10 -10"}, {"shift", 2}},
					{{"start", 8820}, {"end", 44100}, {"pitch", 62}, {"straighten", 0.5}}}}});
	const auto track = run(song.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto event = run(song.client, "audioEvent.add",
		{{"track", track}, {"clip", slow}, {"position", 1000}, {"offset", 4410}, {"length", 22050}})
						   .at("event")
						   .at("id");
	const uint64_t slowMedia = song.mediaOf(slow);

	std::vector<Json> progress;
	const Json conformed = runJob(song.client, "media.conform", Json::object(), &progress);
	CHECK(conformed.at("media") == Json::array({slowMedia}));
	CHECK(conformed.at("changed").empty());
	// The job says which file it converts.
	REQUIRE(!progress.empty());
	for (const Json& step : progress)
	{
		CHECK(step.at("detail") == "slow.wav");
		CHECK(step.at("progress").get<double>() >= 0.0);
		CHECK(step.at("progress").get<double>() <= 1.0);
	}
	const Json pool = run(song.client, "pool.get");
	const Json slowClip = byId(pool.at("clips"), slow);
	CHECK(slowClip.at("sampleRate") == 48000.0);
	CHECK(slowClip.at("length") == 48000);
	CHECK(fs::u8path(slowClip.at("path").get<std::string>()).parent_path() == song.media);
	CHECK(AudioFileReader::open(slowClip.at("path").get<std::string>())->info().sampleRate == 48000.0);
	CHECK(byId(pool.at("clips"), fine).at("path") == utf8(song.library / "fine.wav"));
	CHECK(fs::exists(song.library / "slow.wav")); // the original stays on disk

	// Events and fades are in the clip's sample frames, which are now the project's.
	const Json project = run(song.client, "project.get");
	const Json played = byId(project.at("audioEvents"), event);
	CHECK(played.at("position") == 1000);
	CHECK(played.at("offset") == 4800);
	CHECK(played.at("length") == 24000);
	CHECK(byId(project.at("clips"), slow).at("fadeIn").at("length") == 4800);
	const Json segments = run(song.client, "clip.getPitchSegments", {{"clip", slow}}).at("segments");
	REQUIRE(segments.size() == 2);
	CHECK(segments[0] ==
		Json{{"start", 4800}, {"end", 9600}, {"pitch", 60.0}, {"curve", "0 10 -10"}, {"shift", 2.0},
			{"straighten", 0.0}});
	CHECK(segments[1].at("start") == 9600);
	CHECK(segments[1].at("end") == 48000);
	CHECK(segments[1].at("straighten") == 0.5);

	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Conform files");
	run(song.client, "history.undo");
	CHECK(byId(run(song.client, "pool.get").at("clips"), slow).at("sampleRate") == 44100.0);
	CHECK(byId(run(song.client, "project.get").at("audioEvents"), event).at("offset") == 4410);

	// A media file given that is missing is refused, and nothing starts.
	writeFile(song.library / "gone.wav", 441, 1, 44100.0);
	const uint64_t gone = song.mediaOf(song.clip(song.library / "gone.wav"));
	song.settle();
	fs::remove(song.library / "gone.wav");
	const size_t jobs = run(song.client, "job.list").at("jobs").size();
	CHECK_THAT(reject(song.client, "media.conform", {{"media", {gone}}}), ContainsSubstring("is missing"));
	CHECK(run(song.client, "job.list").at("jobs").size() == jobs);

	// Without a project file there is no media folder to write into.
	run(song.client, "project.new");
	writeFile(song.library / "other.wav", 441, 1, 44100.0);
	song.clip(song.library / "other.wav");
	CHECK_THAT(reject(song.client, "media.conform", Json::object()), ContainsSubstring("save the project"));
}

TEST_CASE("pool file changes rescale and trim clip analysis and preserve stretched fades", "[integration]")
{
	const bool conform = GENERATE(false, true);
	CAPTURE(conform);
	SavedProject song;
	writeFile(song.library / "source.wav", 24000, 1, 24000);
	const uint64_t clip = song.clip(song.library / "source.wav");
	const uint64_t media = song.mediaOf(clip);
	run(song.client, "clip.setWarp", {{"clip", clip}, {"tempo", 120}, {"gridStart", 100}});
	for (const auto& [beat, frame] : std::vector<std::pair<int, int>>{{1, 6000}, {2, 20000}})
		run(song.client, "clip.adjustGrid", {{"clip", clip}, {"mode", "beat"}, {"beat", beat}, {"frame", frame}});
	for (const auto& [position, target] : std::vector<std::pair<int, int>>{{8000, 10000}, {20000, 21000}})
		run(song.client, "clip.addWarpMarker", {{"clip", clip}, {"position", position}, {"target", target}});
	run(song.client, "clip.setHitpoints",
		{{"clip", clip},
			{"hitpoints",
				Json::array({{{"position", 3000}, {"peak", -3}, {"intensity", 1}, {"locked", true}},
					{{"position", 22000}, {"peak", -6}, {"intensity", 0.5}}})}});
	run(song.client, "clip.setHitpointFilter", {{"clip", clip}, {"minimumLength", 240}});
	for (const auto& [start, end] : std::vector<std::pair<int, int>>{{4000, 16000}, {20000, 23000}})
		run(song.client, "clip.addRegion", {{"clip", clip}, {"start", start}, {"end", end}, {"name", "Section"}});
	const Json stretched = run(song.client, "clip.add", {{"media", media}}).at("clip").at("id");
	run(song.client, "clip.setWarp", {{"clip", stretched}, {"musical", true}, {"tempo", 240}, {"gridStart", 20000}});
	const Json track = run(song.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json sourceEvent =
		run(song.client, "audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}}).at("event").at("id");
	run(song.client, "quantize.createWarpMarkers", {{"events", {sourceEvent}}});
	const Json originals = byId(run(song.client, "project.get").at("clips"), clip).at("warp").at("markers");
	REQUIRE(originals.size() == 4);
	run(song.client, "quantize.set", {{"preset", "1/16"}, {"settings", {{"warpQuantize", true}}}});
	run(song.client, "quantize.apply", {{"events", {sourceEvent}}});
	const Json quantized = byId(run(song.client, "project.get").at("clips"), clip).at("warp");
	REQUIRE(quantized.at("created") == Json::array({3000, 22000}));
	REQUIRE(quantized.at("quantizeOrigin").at("original") == originals);
	REQUIRE(quantized.at("markers") != originals);
	REQUIRE(quantized.at("quantizeOrigin").at("quantized") == quantized.at("markers"));
	const Json event = run(song.client, "audioEvent.add",
		{{"track", track}, {"clip", stretched}, {"offset", 1000}, {"length", 2000}, {"position", 0}})
						   .at("event")
						   .at("id");
	run(song.client, "audioEvent.setFades", {{"event", event}, {"fadeIn", {{"length", 3000}}}});
	const Json before = run(song.client, "project.get");
	if (conform)
	{
		runJob(song.client, "media.conform");
	}
	else
	{
		writeFile(song.library / "short.wav", 12000, 1, 24000);
		run(song.client, "media.relink",
			{{"files", Json::array({{{"media", media}, {"path", utf8(song.library / "short.wav")}}})}});
	}
	const int scale = conform ? 2 : 1;
	const Json after = run(song.client, "project.get");
	const Json changed = byId(after.at("clips"), clip);
	const Json& warp = changed.at("warp");
	CHECK(warp.at("gridStart") == 100 * scale);
	CHECK(warp.at("tempo") == 120);
	REQUIRE(warp.at("beats").size() == (conform ? 2 : 1));
	CHECK(warp.at("beats").at(0) == Json{{"beat", 1}, {"frame", 6000 * scale}});
	const Json created = conform ? Json::array({6000, 44000}) : Json::array({3000});
	CHECK(warp.at("created") == created);
	Json rescaledOriginals = Json::array({{{"position", 3000 * scale}, {"target", 3750 * scale}},
		{{"position", 8000 * scale}, {"target", 10000 * scale}}});
	Json ownMarkers = Json::array({{{"position", 8000 * scale}, {"target", 10000 * scale}}});
	if (conform)
	{
		rescaledOriginals.push_back({{"position", 40000}, {"target", 42000}});
		rescaledOriginals.push_back({{"position", 44000}, {"target", 45000}});
		ownMarkers.push_back({{"position", 40000}, {"target", 42000}});
	}
	Json rescaledQuantized = Json::array();
	for (size_t i = 0; i < rescaledOriginals.size(); ++i)
	{
		const Json& marker = quantized.at("markers").at(i);
		rescaledQuantized.push_back({{"position", marker.at("position").get<int64_t>() * scale},
			{"target", marker.at("target").get<int64_t>() * scale}});
	}
	CHECK(warp.at("markers") == rescaledQuantized);
	CHECK(warp.at("quantizeOrigin").at("original") == rescaledOriginals);
	CHECK(warp.at("quantizeOrigin").at("quantized") == rescaledQuantized);
	REQUIRE(changed.at("hitpoints").size() == (conform ? 2 : 1));
	CHECK(changed.at("hitpoints").at(0).at("position") == 3000 * scale);
	CHECK(changed.at("hitpoints").at(0).at("locked") == true);
	CHECK(changed.at("hitpointFilter").at("minimumLength") == 240 * scale);
	REQUIRE(changed.at("regions").size() == (conform ? 2 : 1));
	CHECK(changed.at("regions").at(0).at("start") == 4000 * scale);
	CHECK(changed.at("regions").at(0).at("end") == (conform ? 32000 : 12000));
	const Json played = byId(after.at("audioEvents"), event);
	CHECK(byId(after.at("clips"), stretched).at("warp").at("gridStart") == (conform ? 40000 : 11999));
	CHECK(played.at("fadeIn").at("length") == 3000 * scale);
	CHECK(played.at("fadeIn").at("length") <= played.at("fadeRoom"));
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get") == before);
	run(song.client, "history.redo");
	CHECK(run(song.client, "project.get") == after);
	run(song.client, "quantize.reset", {{"events", {sourceEvent}}});
	const Json reset = byId(run(song.client, "project.get").at("clips"), clip).at("warp");
	CHECK(reset.at("markers") == rescaledOriginals);
	CHECK(reset.at("created") == created);
	CHECK(!reset.contains("quantizeOrigin"));
	run(song.client, "quantize.resetWarpMarkers", {{"events", {sourceEvent}}});
	const Json removed = byId(run(song.client, "project.get").at("clips"), clip).at("warp");
	CHECK(removed.at("markers") == ownMarkers);
	CHECK(!removed.contains("created"));
	// The trimmed definition no longer prevents later edits.
	run(song.client, "clip.setWarp", {{"clip", clip}, {"tempo", 121}});
	run(song.client, "clip.setWarpMarker", {{"clip", clip}, {"position", 8000 * scale}, {"target", 10000 * scale}});
}

TEST_CASE("pool file changes move slice and quantize reset origins in every track version", "[integration]")
{
	const std::string change = GENERATE("conform", "resampled", "short");
	const bool inactive = GENERATE(false, true);
	CAPTURE(change, inactive);
	SavedProject song;
	writeFile(song.library / "source.wav", 24000, 1, 24000);
	const uint64_t clip = song.clip(song.library / "source.wav");
	const Json track = run(song.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto add = [&](int64_t position, int64_t offset, int64_t length)
	{
		return run(song.client, "audioEvent.add",
			{{"track", track}, {"clip", clip}, {"position", position}, {"offset", offset}, {"length", length}})
			.at("event")
			.at("id");
	};
	const Json quantized = add(1000, 3000, 18000);
	const Json next = add(30000, 1000, 8000);
	run(song.client, "quantize.set", {{"preset", "1/16"}});
	run(song.client, "quantize.apply", {{"events", {quantized, next}}});
	run(song.client, "quantize.crossfade", {{"events", {quantized, next}}, {"length", 2.0}});
	const Json quantizeOrigin = song.event(quantized).at("quantizeOrigin");
	REQUIRE(quantizeOrigin.at("original").at("length") != quantizeOrigin.at("quantized").at("length"));
	const Json sliced = add(100000, 3000, 18000);
	run(song.client, "event.setSnapPoint", {{"events", {sliced}}, {"position", 132000}});
	run(song.client, "audioEvent.setFades",
		{{"event", sliced}, {"fadeIn", {{"length", 1000}}}, {"fadeOut", {{"length", 12000}, {"shape", "sCurve"}}}});
	run(song.client, "clip.setHitpoints",
		{{"clip", clip}, {"hitpoints", Json::array({{{"position", 7000}, {"peak", -3}, {"intensity", 1}}})}});
	const Json pieces = run(song.client, "quantize.slice", {{"events", {sliced}}}).at("events");
	REQUIRE(pieces.size() == 2);
	const Json sliceOrigin = song.event(sliced).at("sliceOrigin");
	if (inactive)
		run(song.client, "trackVersion.add", {{"tracks", {track}}});
	const Json before = run(song.client, "project.get");
	const int64_t scale = change == "short" ? 1 : 2;
	const int64_t fileLength = change == "conform" ? 48000 : 12000 * scale;
	if (change == "conform")
	{
		runJob(song.client, "media.conform");
	}
	else
	{
		writeFile(song.library / "replacement.wav", fileLength, 1, 24000.0 * static_cast<double>(scale));
		run(song.client, change == "short" ? "media.relink" : "media.relinkResampled",
			{{"files",
				Json::array({{{"media", song.mediaOf(clip)}, {"path", utf8(song.library / "replacement.wav")}}})}});
	}
	const Json after = run(song.client, "project.get");
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get") == before);
	run(song.client, "history.redo");
	CHECK(run(song.client, "project.get") == after);
	if (inactive)
		run(song.client, "trackVersion.activate", {{"tracks", {track}}, {"version", 1}});
	const auto movedTiming = [&](Json timing)
	{
		const int64_t offset = timing.at("offset").get<int64_t>() * scale;
		const int64_t end = offset + (timing.at("length").get<int64_t>() * scale);
		timing["offset"] = std::min(offset, fileLength - 1);
		timing["length"] = std::max<int64_t>(std::min(end, fileLength) - timing.at("offset").get<int64_t>(), 1);
		return timing;
	};
	const Json original = movedTiming(quantizeOrigin.at("original"));
	const Json changedOrigin = song.event(quantized).at("quantizeOrigin");
	CHECK(changedOrigin.at("original") == original);
	CHECK(changedOrigin.at("quantized") == movedTiming(quantizeOrigin.at("quantized")));
	Json expectedSlice = sliceOrigin;
	expectedSlice["timing"] = movedTiming(sliceOrigin.at("timing"));
	expectedSlice["snapPoint"] = std::min(sliceOrigin.at("snapPoint").get<int64_t>() * scale, fileLength - 1);
	expectedSlice["fadeOut"]["length"] =
		std::min<int64_t>(12000 * scale, expectedSlice.at("timing").at("length").get<int64_t>() - (1000 * scale));
	CHECK(song.event(sliced).at("sliceOrigin") == expectedSlice);
	run(song.client, "quantize.reset", {{"events", {quantized, next}}});
	const Json reset = song.event(quantized);
	for (const auto* field : {"position", "offset", "length", "crossfade"})
		CHECK(reset.at(field) == original.at(field));
	run(song.client, "quantize.resetSlices", {{"events", pieces}});
	const Json joined = song.event(sliced);
	for (const auto* field : {"position", "offset", "length", "crossfade"})
		CHECK(joined.at(field) == expectedSlice.at("timing").at(field));
	CHECK(joined.at("snapPoint") == expectedSlice.at("snapPoint"));
	CHECK(joined.at("fadeOut") == expectedSlice.at("fadeOut"));
	CHECK(joined.at("offset").get<int64_t>() + joined.at("length").get<int64_t>() <= fileLength);
	CHECK(joined.at("fadeIn").at("length").get<int64_t>() + joined.at("fadeOut").at("length").get<int64_t>() <=
		joined.at("length").get<int64_t>());
}

TEST_CASE("pool reset origins rescale crossfades using each source event's file", "[integration]")
{
	const bool slice = GENERATE(false, true);
	const bool changedDestination = GENERATE(false, true);
	const bool shorten = GENERATE(false, true);
	CAPTURE(slice, changedDestination, shorten);
	SavedProject song;
	writeFile(song.library / "source.wav", 24000, 1, 24000);
	writeFile(song.library / "other.wav", 48000, 1);
	const uint64_t source = song.clip(song.library / "source.wav");
	const uint64_t destination = changedDestination ? source : song.clip(song.library / "other.wav");
	const Json track = run(song.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json from =
		run(song.client, "audioEvent.add", {{"track", track}, {"clip", source}, {"position", 0}, {"length", 9000}})
			.at("event")
			.at("id");
	const Json to = run(song.client, "audioEvent.add",
		{{"track", track}, {"clip", destination}, {"position", 1000}, {"offset", 2000}, {"length", 18000}})
						.at("event")
						.at("id");
	run(song.client, "crossfade.set", {{"from", from}, {"to", to}, {"length", 6000}, {"outLength", 8000}});
	const Json crossfade = song.event(to).at("crossfade");
	if (slice)
	{
		run(song.client, "clip.setHitpoints",
			{{"clip", destination},
				{"hitpoints", Json::array({{{"position", 7000}, {"peak", -3}, {"intensity", 1}}})}});
		run(song.client, "quantize.slice", {{"events", {to}}});
		// Only the saved origin now refers to the source file, so it must be visited independently.
		run(song.client, "crossfade.remove", {{"event", to}});
	}
	else
	{
		run(song.client, "quantize.set", {{"preset", "1/16"}});
		run(song.client, "quantize.apply", {{"events", {to}}});
	}
	run(song.client, "trackVersion.add", {{"tracks", {track}}});
	if (shorten)
	{
		writeFile(song.library / "short.wav", 6000, 1, 24000);
		run(song.client, "media.relink",
			{{"files", Json::array({{{"media", song.mediaOf(source)}, {"path", utf8(song.library / "short.wav")}}})}});
	}
	else
	{
		runJob(song.client, "media.conform");
	}
	run(song.client, "trackVersion.activate", {{"tracks", {track}}, {"version", 1}});
	Json expected = crossfade;
	expected["outLength"] = shorten ? 6000 : 16000;
	if (changedDestination)
		expected["length"] = shorten ? 4000 : 12000;
	if (slice)
	{
		CHECK(song.event(to).at("sliceOrigin").at("timing").at("crossfade") == expected);
		run(song.client, "quantize.resetSlices", {{"events", {to}}});
	}
	else
	{
		const Json origin = song.event(to).at("quantizeOrigin");
		CHECK(origin.at("original").at("crossfade") == expected);
		CHECK(origin.at("quantized").at("crossfade") == expected);
		run(song.client, "quantize.reset", {{"events", {to}}});
	}
	CHECK(song.event(to).at("crossfade") == expected);
}

TEST_CASE("pool slice origins keep stretched fade room and clamp offsets beyond shorter files", "[integration]")
{
	const bool conform = GENERATE(false, true);
	const int64_t offset = GENERATE(1000, 2000);
	CAPTURE(conform, offset);
	SavedProject song;
	writeFile(song.library / "source.wav", 4000, 1, 24000);
	const uint64_t clip = song.clip(song.library / "source.wav");
	run(song.client, "clip.setWarp", {{"clip", clip}, {"musical", true}, {"tempo", 240}});
	const Json track = run(song.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json event = run(song.client, "audioEvent.add",
		{{"track", track}, {"clip", clip}, {"position", 1000}, {"offset", offset}, {"length", 2000}})
						   .at("event")
						   .at("id");
	run(song.client, "audioEvent.setFades", {{"event", event}, {"fadeOut", {{"length", 3000}}}});
	run(song.client, "clip.setHitpoints",
		{{"clip", clip}, {"hitpoints", Json::array({{{"position", offset + 500}, {"peak", -3}, {"intensity", 1}}})}});
	REQUIRE(run(song.client, "quantize.slice", {{"events", {event}}}).at("events").size() == 2);
	if (conform)
	{
		runJob(song.client, "media.conform");
	}
	else
	{
		writeFile(song.library / "short.wav", 1200, 1, 24000);
		run(song.client, "media.relink",
			{{"files", Json::array({{{"media", song.mediaOf(clip)}, {"path", utf8(song.library / "short.wav")}}})}});
	}
	run(song.client, "quantize.resetSlices", {{"events", {event}}});
	const Json joined = song.event(event);
	const int64_t length = conform ? 4000 : std::max<int64_t>(1200 - offset, 1);
	CHECK(joined.at("offset") == (conform ? offset * 2 : std::min<int64_t>(offset, 1199)));
	CHECK(joined.at("length") == length);
	CHECK(joined.at("fadeOut").at("length") == (conform ? 6000 : length * 2));
	CHECK(joined.at("fadeOut").at("length") <= joined.at("fadeRoom"));
	CHECK(joined.at("snapPoint").is_null());
}

TEST_CASE("pool file changes keep empty quantize originals removable", "[integration]")
{
	const bool conform = GENERATE(false, true);
	CAPTURE(conform);
	SavedProject song;
	writeFile(song.library / "source.wav", 24000, 1, 24000);
	const uint64_t clip = song.clip(song.library / "source.wav");
	const Json track = run(song.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const Json first =
		run(song.client, "audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 1000}, {"length", 10000}})
			.at("event")
			.at("id");
	const Json next = run(song.client, "audioEvent.add",
		{{"track", track}, {"clip", clip}, {"position", 21000}, {"offset", 10000}, {"length", 14000}})
						  .at("event")
						  .at("id");
	run(song.client, "quantize.set", {{"preset", "1/4"}});
	run(song.client, "quantize.apply", {{"events", {first, next}}});
	run(song.client, "quantize.crossfade", {{"events", {first, next}}, {"length", 2.0}});
	const Json tail = run(song.client, "event.split", {{"events", {first}}, {"positions", {20048}}}).at("events").at(0);
	REQUIRE(song.event(tail).at("quantizeOrigin").at("original").at("length") == 0);
	if (conform)
	{
		runJob(song.client, "media.conform");
	}
	else
	{
		writeFile(song.library / "short.wav", 10000, 1, 24000);
		run(song.client, "media.relink",
			{{"files", Json::array({{{"media", song.mediaOf(clip)}, {"path", utf8(song.library / "short.wav")}}})}});
	}
	CHECK(song.event(tail).at("quantizeOrigin").at("original").at("length") == 0);
	CHECK(run(song.client, "quantize.reset", {{"events", {first, next, tail}}}).at("removed") == Json::array({tail}));
}

TEST_CASE("pool resampling drops coincident anchors and empty regions", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "source.wav", 24, 1);
	writeFile(song.library / "resampled.wav", 4, 1, 8000);
	const uint64_t clip = song.clip(song.library / "source.wav");
	run(song.client, "clip.setWarp", {{"clip", clip}, {"tempo", 120}});
	for (const auto& [beat, frame] : std::vector<std::pair<int, int>>{{1, 1}, {2, 2}, {3, 7}})
		run(song.client, "clip.adjustGrid", {{"clip", clip}, {"mode", "beat"}, {"beat", beat}, {"frame", frame}});
	Json hitpoints = Json::array();
	for (const int position : {1, 2, 3, 4, 23})
	{
		run(song.client, "clip.addWarpMarker", {{"clip", clip}, {"position", position}});
		hitpoints.push_back({{"position", position}, {"peak", -3}, {"intensity", 1}});
	}
	run(song.client, "clip.setHitpoints", {{"clip", clip}, {"hitpoints", hitpoints}});
	for (const auto& [start, end] : std::vector<std::pair<int, int>>{{1, 2}, {3, 23}})
		run(song.client, "clip.addRegion", {{"clip", clip}, {"start", start}, {"end", end}});
	const Json before = run(song.client, "project.get");
	run(song.client, "media.relinkResampled",
		{{"files", Json::array({{{"media", song.mediaOf(clip)}, {"path", utf8(song.library / "resampled.wav")}}})}});
	const Json changed = byId(run(song.client, "project.get").at("clips"), clip);
	CHECK(changed.at("warp").at("beats") == Json::array({{{"beat", 3}, {"frame", 1}}}));
	CHECK(changed.at("warp").at("markers") == Json::array({{{"position", 1}, {"target", 1}}}));
	REQUIRE(changed.at("hitpoints").size() == 2);
	CHECK(changed.at("hitpoints").at(0).at("position") == 0);
	CHECK(changed.at("hitpoints").at(1).at("position") == 1);
	REQUIRE(changed.at("regions").size() == 1);
	CHECK(changed.at("regions").at(0).at("start") == 1);
	CHECK(changed.at("regions").at(0).at("end") == 4);
	run(song.client, "clip.setWarp", {{"clip", clip}, {"tempo", 121}});
	run(song.client, "history.undo");
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get") == before);
}

TEST_CASE("media.conform converts a media file given twice once", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "slow.wav", 44100, 2, 44100.0);
	const uint64_t slow = song.clip(song.library / "slow.wav");
	const auto track = run(song.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto event = run(song.client, "audioEvent.add",
		{{"track", track}, {"clip", slow}, {"position", 0}, {"offset", 4410}, {"length", 22050}})
						   .at("event")
						   .at("id");
	const uint64_t media = song.mediaOf(slow);

	CHECK(runJob(song.client, "media.conform", {{"media", {media, media}}}).at("media") == Json::array({media}));
	CHECK(filesIn(song.media) == 1);
	CHECK(byId(run(song.client, "pool.get").at("clips"), slow).at("sampleRate") == 48000.0);
	CHECK(song.event(event).at("offset") == 4800);
	CHECK(song.event(event).at("length") == 24000);
}

TEST_CASE(
	"media.conform scales event fades, snap points and crossfades in the frames each is counted in", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "slow.wav", 44100, 1, 44100.0);
	writeFile(song.library / "fine.wav", 48000, 1);
	const uint64_t slow = song.clip(song.library / "slow.wav");
	const uint64_t fine = song.clip(song.library / "fine.wav");
	run(song.client, "clip.setFades", {{"clip", slow}, {"fadeOut", {{"length", 2205}}}});
	const auto track = run(song.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto add = [&song, &track](uint64_t clip, int64_t position, int64_t offset, int64_t length)
	{
		return run(song.client, "audioEvent.add",
			{{"track", track}, {"clip", clip}, {"position", position}, {"offset", offset}, {"length", length}})
			.at("event")
			.at("id");
	};
	// first (44.1 kHz) crossfades into second (48 kHz), which crossfades into third (44.1 kHz). A crossfade's length
	// is in the frames of the event it goes into, its outLength in those of the event it comes from.
	const auto first = add(slow, 0, 4410, 22050);   // project samples 0 to 24000
	const auto second = add(fine, 12000, 0, 24000); // 12000 to 36000
	const auto third = add(slow, 30000, 0, 22050);  // 30000 to 54000
	run(song.client, "audioEvent.setFades", {{"event", first}, {"fadeIn", {{"length", 441}}}});
	run(song.client, "audioEvent.setFades", {{"event", third}, {"fadeOut", {{"length", 2205}}}});
	run(song.client, "event.setSnapPoint", {{"events", {first}}, {"position", 12000}});
	run(song.client, "crossfade.set", {{"from", first}, {"to", second}, {"length", 9600}, {"outLength", 8820}});
	run(song.client, "crossfade.set", {{"from", second}, {"to", third}, {"length", 4410}, {"outLength", 4800}});
	const auto snapPoint = song.event(first).at("snapPoint").get<int64_t>();
	run(song.client, "clip.set", {{"clip", slow}, {"snapPoint", 22050}});

	runJob(song.client, "media.conform");
	CHECK(byId(run(song.client, "pool.get").at("clips"), slow).at("snapPoint") == 24000); // the clip's own, scaled
	CHECK(byId(run(song.client, "project.get").at("clips"), slow).at("fadeOut").at("length") == 2400);
	const Json a = song.event(first);
	CHECK(a.at("offset") == 4800);
	CHECK(a.at("length") == 24000);
	CHECK(a.at("fadeIn").at("length") == 480);
	CHECK(a.at("snapPoint") == std::llround(static_cast<double>(snapPoint) * 48000.0 / 44100.0));
	const Json b = song.event(second);
	CHECK(b.at("offset") == 0);
	CHECK(b.at("length") == 24000);
	CHECK(b.at("crossfade").at("length") == 9600);    // second's frames, which stay
	CHECK(b.at("crossfade").at("outLength") == 9600); // first's frames, now at 48 kHz
	const Json c = song.event(third);
	CHECK(c.at("length") == 24000);
	CHECK(c.at("fadeOut").at("length") == 2400);
	CHECK(c.at("crossfade").at("length") == 4800);    // third's frames, now at 48 kHz
	CHECK(c.at("crossfade").at("outLength") == 4800); // second's frames, which stay

	run(song.client, "history.undo");
	CHECK(song.event(first).at("snapPoint") == snapPoint);
	CHECK(byId(run(song.client, "pool.get").at("clips"), slow).at("snapPoint") == 22050);
	CHECK(song.event(second).at("crossfade").at("outLength") == 8820);
	CHECK(song.event(third).at("crossfade").at("length") == 4410);
}

TEST_CASE("media.conform with a merge key joins the last step if it has the key", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "fast.wav", 4800, 1);
	const uint64_t media = song.mediaOf(song.clip(song.library / "fast.wav"));
	const auto setRate = [&song](double rate, const std::string& key)
	{
		run(song.client, "history.transaction",
			{{"description", "Project Setup"}, {"merge", key},
				{"commands", Json::array({{{"command", "project.set"}, {"parameters", {{"sampleRate", rate}}}}})}});
	};

	// It runs as a job, so a transaction can't wait for it.
	CHECK_THAT(reject(song.client, "history.transaction",
				   {{"description", "Project Setup"}, {"commands", Json::array({{{"command", "media.conform"}}})}}),
		ContainsSubstring("can't be part of a transaction"));

	// As the project setup dialog does: a new sample rate, then the files conformed to it, as one undo step.
	setRate(44100.0, "setup 1");
	const size_t before = steps(song.client);
	CHECK(runJob(song.client, "media.conform", {{"merge", "setup 1"}}).at("media") == Json::array({media}));
	CHECK(steps(song.client) == before);
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Project Setup");
	const Json conformed = byId(run(song.client, "project.get").at("media"), media);
	CHECK(conformed.at("sampleRate") == 44100.0);
	CHECK(conformed.at("length") == 4410);
	CHECK(fs::u8path(conformed.at("path").get<std::string>()).parent_path() == song.media);
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get").at("sampleRate") == 48000.0);
	CHECK(byId(run(song.client, "project.get").at("media"), media).at("sampleRate") == 48000.0);

	// After another step, or with another key, the files are a step of their own.
	setRate(32000.0, "setup 2");
	run(song.client, "track.add", {{"type", "audio"}});
	CHECK(runJob(song.client, "media.conform", {{"merge", "setup 2"}}).at("media") == Json::array({media}));
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Conform files");
	setRate(22050.0, "setup 3");
	CHECK(runJob(song.client, "media.conform", {{"merge", "setup 4"}}).at("media") == Json::array({media}));
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Conform files");
	run(song.client, "history.undo");
	CHECK(byId(run(song.client, "project.get").at("media"), media).at("sampleRate") == 32000.0);
	CHECK(run(song.client, "project.get").at("sampleRate") == 22050.0);
}

TEST_CASE("media.locate looks through a folder as a job, while other commands are answered", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "kick.wav", 4800, 1);
	const uint64_t kick = song.mediaOf(song.clip(song.library / "kick.wav"));
	song.save();
	song.settle();
	// A few thousand files to look through, and the missing one among them.
	const fs::path moved = song.dir.path() / "moved";
	fillFolder(moved, 50);
	fs::rename(song.library / "kick.wav", moved / "folder49" / "kick.wav");
	song.reopen();

	// transport.locate is answered while the job looks.
	std::vector<Json> progress;
	const Json finished = test::whileHeld(
		song.engine, song.client, "media.locate", {{"folder", utf8(moved)}},
		[&song](uint64_t /*job*/) { run(song.client, "transport.locate", {{"position", 0}}); }, &progress);
	INFO(finished.dump());
	REQUIRE(finished.at("state") == "done");
	CHECK(finished.at("result").at("relinked") == Json::array({kick}));
	CHECK(finished.at("result").at("missing").empty());
	CHECK(fs::equivalent(
		fs::u8path(byId(run(song.client, "project.get").at("media"), kick).at("path").get<std::string>()),
		moved / "folder49" / "kick.wav"));
	// It says where it looks.
	REQUIRE(!progress.empty());
	CHECK(progress.front().at("detail").get<std::string>().find(utf8(moved)) == 0);
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Locate missing files");
}

TEST_CASE("media.locate relinks the files it found but one that no longer fits, which it reports", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "kick.wav", 4800, 1);
	writeFile(song.library / "snare.wav", 48000, 1);
	const uint64_t kick = song.mediaOf(song.clip(song.library / "kick.wav"));
	const uint64_t snare = song.mediaOf(song.clip(song.library / "snare.wav"));
	song.settle();
	// snare is pointed at a 44.1 kHz file at its path, which then goes missing with kick: media.locate looks for both
	// and finds them in a folder of 2500 files.
	writeFile(song.library / "snare.wav", 44100, 1, 44100.0);
	run(song.client, "media.relinkResampled",
		{{"files", Json::array({{{"media", snare}, {"path", utf8(song.library / "snare.wav")}}})}});
	song.settle();
	const fs::path moved = song.dir.path() / "moved";
	fillFolder(moved, 50);
	fs::rename(song.library / "kick.wav", moved / "folder49" / "kick.wav");
	fs::rename(song.library / "snare.wav", moved / "folder49" / "snare.wav");

	// While the job looks, undo takes snare back to 48 kHz: it keeps its path, so the job's entry for it still
	// applies by from, but the file found no longer fits. The job relinks kick all the same.
	const Json finished = test::whileHeld(song.engine, song.client, "media.locate", {{"folder", utf8(moved)}},
		[&song](uint64_t /*job*/) { run(song.client, "history.undo"); });
	INFO(finished.dump());
	REQUIRE(finished.at("state") == "done");
	CHECK(finished.at("result").at("relinked") == Json::array({kick}));
	CHECK(finished.at("result").at("changed") == Json::array({snare}));
	CHECK(finished.at("result").at("missing").empty());
	const Json project = run(song.client, "project.get");
	CHECK(fs::equivalent(
		fs::u8path(byId(project.at("media"), kick).at("path").get<std::string>()), moved / "folder49" / "kick.wav"));
	const Json kept = byId(project.at("media"), snare);
	CHECK(kept.at("path") == utf8(song.library / "snare.wav"));
	CHECK(kept.at("sampleRate") == 48000.0);
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Locate missing files");
}

TEST_CASE("job.cancel stops media.locate, which then changes nothing", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "kick.wav", 4800, 1);
	const uint64_t kick = song.mediaOf(song.clip(song.library / "kick.wav"));
	song.save();
	song.settle();
	const fs::path moved = song.dir.path() / "moved";
	fillFolder(moved, 50);
	fs::rename(song.library / "kick.wav", moved / "folder49" / "kick.wav");
	song.reopen();
	const size_t before = steps(song.client);

	const Json cancelled = cancelJob(song, "media.locate", {{"folder", utf8(moved)}});
	CHECK(cancelled.at("state") == "cancelled");
	CHECK(run(song.client, "pool.get").at("missingFiles") == 1);
	CHECK(byId(run(song.client, "project.get").at("media"), kick).at("path") == utf8(song.library / "kick.wav"));
	CHECK(steps(song.client) == before);
}

TEST_CASE("job.cancel stops media.conform, which then leaves no file behind and changes nothing", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "slow.wav", 441000, 2, 44100.0); // ten seconds
	const uint64_t slow = song.mediaOf(song.clip(song.library / "slow.wav"));
	const size_t before = steps(song.client);

	const Json cancelled = cancelJob(song, "media.conform", {{"media", {slow}}});
	CHECK(cancelled.at("state") == "cancelled");
	CHECK((!fs::exists(song.media) || filesIn(song.media) == 0));
	const Json media = byId(run(song.client, "project.get").at("media"), slow);
	CHECK(media.at("path") == utf8(song.library / "slow.wav"));
	CHECK(media.at("sampleRate") == 44100.0);
	CHECK(steps(song.client) == before);
}

TEST_CASE("an edit made while media.locate or media.conform runs is kept", "[integration]")
{
	SECTION("a missing file removed while media.locate looks for it")
	{
		SavedProject song;
		writeFile(song.library / "kick.wav", 4800, 1);
		const uint64_t kick = song.mediaOf(song.clip(song.library / "kick.wav"));
		song.save();
		song.settle();
		const fs::path moved = song.dir.path() / "moved";
		fillFolder(moved, 50);
		fs::rename(song.library / "kick.wav", moved / "folder49" / "kick.wav");
		song.reopen();

		const Json finished = test::whileHeld(song.engine, song.client, "media.locate", {{"folder", utf8(moved)}},
			[&song](uint64_t /*job*/) { run(song.client, "media.removeMissing"); });
		INFO(finished.dump());
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("relinked").empty());
		CHECK(finished.at("result").at("changed") == Json::array({kick}));
		const Json project = run(song.client, "project.get");
		for (const Json& media : project.at("media"))
			CHECK(media.at("id") != kick);
		CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Remove missing files");
	}
	SECTION("a media file relinked by hand while media.conform converts it")
	{
		SavedProject song;
		writeFile(song.library / "slow.wav", 441000, 2, 44100.0);
		writeFile(song.library / "other.wav", 4410, 2, 44100.0);
		const uint64_t slow = song.mediaOf(song.clip(song.library / "slow.wav"));

		const Json finished = test::whileHeld(song.engine, song.client, "media.conform", {{"media", {slow}}},
			[&song, slow](uint64_t /*job*/)
			{
				run(song.client, "media.relink",
					{{"files", Json::array({{{"media", slow}, {"path", utf8(song.library / "other.wav")}}})}});
			});
		INFO(finished.dump());
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("media").empty());
		CHECK(finished.at("result").at("changed") == Json::array({slow}));
		const Json media = byId(run(song.client, "project.get").at("media"), slow);
		CHECK(media.at("path") == utf8(song.library / "other.wav"));
		CHECK(media.at("sampleRate") == 44100.0);
		CHECK((!fs::exists(song.media) || filesIn(song.media) == 0));
		CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Relink media files");
	}
	SECTION("the project's sample rate changed while media.conform converts to the old one")
	{
		SavedProject song;
		writeFile(song.library / "slow.wav", 441000, 2, 44100.0);
		const uint64_t slow = song.mediaOf(song.clip(song.library / "slow.wav"));

		const Json finished = test::whileHeld(song.engine, song.client, "media.conform", {{"media", {slow}}},
			[&song](uint64_t /*job*/) { run(song.client, "project.set", {{"sampleRate", 96000.0}}); });
		INFO(finished.dump());
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("media").empty());
		CHECK(finished.at("result").at("changed") == Json::array({slow}));
		const Json media = byId(run(song.client, "project.get").at("media"), slow);
		CHECK(media.at("path") == utf8(song.library / "slow.wav"));
		CHECK(media.at("sampleRate") == 44100.0);
		CHECK((!fs::exists(song.media) || filesIn(song.media) == 0));
		CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Change project");
	}
}

TEST_CASE("media.relinkResampled points media files at files at another rate and checks them", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "slow.wav", 44100, 1, 44100.0);
	writeFile(song.library / "fast.wav", 48000, 1);
	writeFile(song.library / "stereo.wav", 48000, 2);
	writeFile(song.library / "empty.wav", 0, 1);
	const uint64_t slow = song.clip(song.library / "slow.wav");
	const uint64_t media = song.mediaOf(slow);
	const auto track = run(song.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	const auto event = run(song.client, "audioEvent.add",
		{{"track", track}, {"clip", slow}, {"position", 0}, {"offset", 4410}, {"length", 22050}})
						   .at("event")
						   .at("id");
	run(song.client, "audioEvent.setVolumeCurve",
		{{"event", event}, {"points", {{{"position", 8820}, {"volume", -6.0}}}}});
	const auto relink = [&song](Json file)
	{ return song.client.call("media.relinkResampled", {{"files", Json::array({std::move(file)})}}); };
	const std::string fast = utf8(song.library / "fast.wav");
	const std::string from = utf8(song.library / "slow.wav");
	const size_t before = steps(song.client);

	// Files that don't fit, and media files that aren't there, are refused and change nothing.
	CHECK_THAT(relink({{"media", 999}, {"path", fast}}).error, ContainsSubstring("999"));
	CHECK_THAT(
		relink({{"media", media}, {"path", utf8(song.library / "stereo.wav")}}).error, ContainsSubstring("channels"));
	CHECK(!relink({{"media", media}, {"path", utf8(song.library / "nowhere.wav")}}).ok());
	CHECK_THAT(relink({{"media", media}, {"path", utf8(song.library / "empty.wav")}}).error,
		ContainsSubstring("no sample frames"));
	CHECK_THAT(reject(song.client, "media.relinkResampled",
				   {{"files", Json::array({{{"media", media}, {"path", fast}}, {{"media", media}, {"path", fast}}})}}),
		ContainsSubstring("twice"));
	// Also when an entry wouldn't apply: each media file can be given once.
	CHECK_THAT(reject(song.client, "media.relinkResampled",
				   {{"files",
					   Json::array({{{"media", media}, {"path", fast}, {"from", fast}},
						   {{"media", media}, {"path", fast}, {"from", from}}})}}),
		ContainsSubstring("twice"));
	CHECK(steps(song.client) == before);

	// A media file that moved on, was removed or is at another rate meanwhile is skipped.
	const auto skippedBy = [&song](const Json& file)
	{ return run(song.client, "media.relinkResampled", {{"files", Json::array({file})}}).at("skipped"); };
	CHECK(skippedBy({{"media", media}, {"path", fast}, {"from", fast}}) == Json::array({media}));
	CHECK(skippedBy({{"media", 999}, {"path", fast}, {"from", from}}) == Json::array({999}));
	CHECK(skippedBy({{"media", media}, {"path", fast}, {"from", from}, {"fromSampleRate", 48000.0}}) ==
		Json::array({media}));
	// So is every entry once the project is at another sample rate than the files were made for, or another project
	// is open.
	Json skipped = run(song.client, "media.relinkResampled",
		{{"files", Json::array({{{"media", media}, {"path", fast}}})}, {"projectSampleRate", 44100.0}});
	CHECK(skipped.at("skipped") == Json::array({media}));
	const auto project = run(song.client, "project.revision").at("project").get<uint64_t>();
	skipped = run(song.client, "media.relinkResampled",
		{{"files", Json::array({{{"media", media}, {"path", fast}}})}, {"project", project + 1}});
	CHECK(skipped.at("skipped") == Json::array({media}));
	CHECK(steps(song.client) == before);

	// What plays it moves with the new sample frames, as one undo step.
	const Json relinked = run(song.client, "media.relinkResampled",
		{{"files", Json::array({{{"media", media}, {"path", fast}, {"from", from}, {"fromSampleRate", 44100.0}}})},
			{"project", project}});
	CHECK(relinked.at("relinked") == Json::array({media}));
	CHECK(relinked.at("skipped").empty());
	const Json changed = byId(run(song.client, "project.get").at("media"), media);
	CHECK(changed.at("path") == fast);
	CHECK(changed.at("sampleRate") == 48000.0);
	CHECK(changed.at("length") == 48000);
	CHECK(song.event(event).at("offset") == 4800);
	CHECK(song.event(event).at("length") == 24000);
	CHECK(song.event(event).at("volumeCurve").at(0).at("position") == 9600);
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Conform files");
	run(song.client, "history.undo");
	CHECK(song.event(event).at("offset") == 4410);
	CHECK(byId(run(song.client, "project.get").at("media"), media).at("path") == from);
}

TEST_CASE("media.relink skips an entry with length whose file went or changed, and another project", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "a.wav", 4800, 1);
	writeFile(song.library / "b.wav", 4800, 1);
	writeFile(song.library / "c.wav", 4800, 1);
	writeFile(song.library / "a2.wav", 4800, 1);
	writeFile(song.library / "b2.wav", 4799, 1);
	writeFile(song.library / "c2.wav", 4800, 2);
	const uint64_t a = song.mediaOf(song.clip(song.library / "a.wav"));
	const uint64_t b = song.mediaOf(song.clip(song.library / "b.wav"));
	const uint64_t c = song.mediaOf(song.clip(song.library / "c.wav"));
	const uint64_t d = song.mediaOf(song.clip(song.library / "a.wav"));
	const auto entry = [&song](uint64_t media, const std::string& file)
	{ return Json{{"media", media}, {"path", utf8(song.library / file)}, {"length", 4800}}; };
	const size_t before = steps(song.client);

	// Without length, a file that isn't there or doesn't fit is refused.
	CHECK(!song.client
			.call("media.relink", {{"files", Json::array({{{"media", a}, {"path", utf8(song.library / "gone.wav")}}})}})
			.ok());
	CHECK_THAT(reject(song.client, "media.relink",
				   {{"files", Json::array({{{"media", c}, {"path", utf8(song.library / "c2.wav")}}})}}),
		ContainsSubstring("channels"));

	// With it, such entries are skipped and the others relinked: a file that went, one of another length and one
	// that doesn't fit.
	const Json relinked = run(song.client, "media.relink",
		{{"files", Json::array({entry(a, "a2.wav"), entry(b, "b2.wav"), entry(c, "c2.wav"), entry(d, "gone.wav")})}});
	CHECK(relinked.at("relinked") == Json::array({a}));
	CHECK(relinked.at("skipped") == Json::array({b, c, d}));
	CHECK(byId(run(song.client, "project.get").at("media"), a).at("path") == utf8(song.library / "a2.wav"));
	CHECK(byId(run(song.client, "project.get").at("media"), b).at("path") == utf8(song.library / "b.wav"));
	CHECK(steps(song.client) == before + 1);

	// With project, every entry is skipped unless that project is still open.
	const auto project = run(song.client, "project.revision").at("project").get<uint64_t>();
	const Json other = run(song.client, "media.relink",
		{{"files", Json::array({{{"media", b}, {"path", utf8(song.library / "c.wav")}}})}, {"project", project + 1}});
	CHECK(other.at("relinked").empty());
	CHECK(other.at("skipped") == Json::array({b}));
	CHECK(steps(song.client) == before + 1);
	CHECK(run(song.client, "media.relink",
			  {{"files", Json::array({{{"media", b}, {"path", utf8(song.library / "c.wav")}}})}, {"project", project}})
			  .at("relinked") == Json::array({b}));
}

TEST_CASE("media.relink refuses a file without sample frames for a used media file", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "a.wav", 4800, 1);
	writeFile(song.library / "short.wav", 4795, 1);
	writeFile(song.library / "empty.wav", 0, 1);
	const uint64_t clip = song.clip(song.library / "a.wav");
	const uint64_t media = song.mediaOf(clip);
	const auto track = run(song.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	run(song.client, "audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}});
	const auto entry = [&song, media](const std::string& file)
	{ return Json{{"media", media}, {"path", utf8(song.library / file)}}; };
	const Json before = run(song.client, "project.get");
	const size_t steps0 = steps(song.client);

	// Alone, and after a shorter file for the same media file in the same call: refused, nothing changes.
	CHECK_THAT(reject(song.client, "media.relink", {{"files", Json::array({entry("empty.wav")})}}),
		ContainsSubstring("no sample frames"));
	CHECK_THAT(reject(song.client, "media.relink", {{"files", Json::array({entry("short.wav"), entry("empty.wav")})}}),
		ContainsSubstring("no sample frames"));
	const Json after = run(song.client, "project.get");
	CHECK(after.at("media") == before.at("media"));
	CHECK(after.at("audioEvents") == before.at("audioEvents"));
	CHECK(steps(song.client) == steps0);

	// An entry with length is skipped instead.
	Json checked = entry("empty.wav");
	checked["length"] = 0;
	const Json skipped = run(song.client, "media.relink", {{"files", Json::array({checked})}});
	CHECK(skipped.at("relinked").empty());
	CHECK(skipped.at("skipped") == Json::array({media}));
	CHECK(byId(run(song.client, "project.get").at("media"), media).at("length") == 4800);
}

TEST_CASE("a job's final command leaves a project opened while the job runs alone", "[integration]")
{
	// Another version of the song, with the same media files at the same paths, is opened while a job runs for the
	// first one: what the job found, converted or copied isn't for it.
	SavedProject song;
	writeFile(song.library / "kick.wav", 4800, 1);
	writeFile(song.library / "slow.wav", 441000, 2, 44100.0);
	const uint64_t kick = song.mediaOf(song.clip(song.library / "kick.wav"));
	const uint64_t slow = song.mediaOf(song.clip(song.library / "slow.wav"));
	song.save();
	song.settle();
	const fs::path other = song.folder / "Song-2.dawproject";
	fs::copy_file(song.file, other);
	const auto mediaPath = [&song](uint64_t media)
	{ return byId(run(song.client, "project.get").at("media"), media).at("path").get<std::string>(); };
	const auto openOther = [&song, &other](uint64_t /*job*/)
	{ run(song.client, "project.load", {{"path", utf8(other)}}); };

	SECTION("media.locate")
	{
		const fs::path moved = song.dir.path() / "moved";
		fillFolder(moved, 50);
		fs::rename(song.library / "kick.wav", moved / "folder49" / "kick.wav");
		const Json finished = test::whileHeld(
			song.engine, song.client, "media.locate", {{"folder", utf8(moved)}, {"media", {kick}}}, openOther);
		INFO(finished.dump());
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("relinked").empty());
		CHECK(finished.at("result").at("changed") == Json::array({kick}));
		CHECK(mediaPath(kick) == utf8(song.library / "kick.wav"));
	}
	SECTION("media.conform")
	{
		const Json finished =
			test::whileHeld(song.engine, song.client, "media.conform", {{"media", {slow}}}, openOther);
		INFO(finished.dump());
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("media").empty());
		CHECK(finished.at("result").at("changed") == Json::array({slow}));
		CHECK(mediaPath(slow) == utf8(song.library / "slow.wav"));
		CHECK((!fs::exists(song.media) || filesIn(song.media) == 0));
	}
	SECTION("media.prepareArchive")
	{
		const Json finished =
			test::whileHeld(song.engine, song.client, "media.prepareArchive", Json::object(), openOther);
		INFO(finished.dump());
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("copied").empty());
		CHECK(finished.at("result").at("changed") == Json::array({kick, slow}));
		CHECK(mediaPath(slow) == utf8(song.library / "slow.wav"));
		CHECK((!fs::exists(song.media) || filesIn(song.media) == 0));
	}
	CHECK(run(song.client, "project.location").at("file") == utf8(other));
	CHECK(steps(song.client) == 0);
	CHECK(!run(song.client, "project.revision").at("modified").get<bool>());
}

TEST_CASE("audioFile.import with clipsOnly adds files to the pool without tracks or events", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "a.wav", 480);
	writeFile(song.library / "b.wav", 480);
	const Json result = runJob(song.client, "audioFile.import",
		{{"files", {utf8(song.library / "a.wav"), utf8(song.library / "b.wav")}}, {"clipsOnly", true}});
	CHECK(result.at("tracks").empty());
	CHECK(result.at("events").empty());
	CHECK(result.at("media").size() == 2);
	const Json project = run(song.client, "project.get");
	CHECK(project.at("tracks").empty());
	CHECK(project.at("clips").size() == 2);
	CHECK(run(song.client, "pool.get").at("clips").at(0).at("used") == 0);
	CHECK_THAT(reject(song.client, "audioFile.import",
				   {{"files", {utf8(song.library / "a.wav")}}, {"clipsOnly", true}, {"oneTrack", true}}),
		ContainsSubstring("clipsOnly"));
}

TEST_CASE("pool.insert inserts clips on a track aligned by their snap points in one undo step", "[integration]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	writeFile(dir.path() / "a.wav", 4800, 1, 48000.0);
	writeFile(dir.path() / "b.wav", 9600, 2, 48000.0);
	const ObjectId aMedia =
		run(client, "media.add", {{"path", utf8(dir.path() / "a.wav")}}).at("media").at("id").get<ObjectId>();
	const ObjectId a = run(client, "clip.add", {{"media", aMedia}}).at("clip").at("id").get<ObjectId>();
	const ObjectId bMedia =
		run(client, "media.add", {{"path", utf8(dir.path() / "b.wav")}}).at("media").at("id").get<ObjectId>();
	const ObjectId b = run(client, "clip.add", {{"media", bMedia}}).at("clip").at("id").get<ObjectId>();
	// A missing file is a clip as well, and inserts like any other.
	const Json goneMedia = run(client, "media.add",
		{{"path", utf8(dir.path() / "gone.wav")}, {"sampleRate", 48000.0}, {"channels", 1}, {"length", 480}})
							   .at("media");
	const ObjectId gone = run(client, "clip.add", {{"media", goneMedia.at("id")}}).at("clip").at("id").get<ObjectId>();

	CHECK(run(client, "clip.set", {{"clip", a}, {"snapPoint", 1000}}).at("clip").at("snapPoint") == 1000);
	CHECK_THAT(reject(client, "clip.set", {{"clip", a}, {"snapPoint", -1}}), ContainsSubstring("snapPoint"));
	CHECK_THAT(reject(client, "clip.set", {{"clip", a}, {"snapPoint", 4800}}), ContainsSubstring("snapPoint"));
	CHECK(run(client, "clip.set", {{"clip", a}, {"snapPoint", Json()}}).at("clip").at("snapPoint").is_null());
	run(client, "clip.set", {{"clip", a}, {"snapPoint", 1000}});

	const ObjectId track =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<ObjectId>();
	const Json before = run(client, "project.get");
	const size_t beforeSteps = steps(client);
	const auto historyPosition = [&client] { return run(client, "history.get").at("position").get<size_t>(); };
	const size_t beforePosition = historyPosition();
	const Json inserted = run(
		client, "pool.insert", {{"clips", {a, b, gone}}, {"track", track}, {"position", 48000}, {"oneTrack", true}});
	CHECK(inserted.at("tracks").empty());
	REQUIRE(inserted.at("events").size() == 3);
	Json project = run(client, "project.get");
	CHECK(project.at("media").size() == before.at("media").size());
	CHECK(project.at("clips").size() == before.at("clips").size());
	REQUIRE(project.at("audioEvents").size() == 3);
	const Json first = byId(project.at("audioEvents"), inserted.at("events").at(0));
	CHECK(first.at("track") == track);
	CHECK(first.at("clip") == a);
	CHECK(first.at("position") == 47000);
	CHECK(first.at("offset") == 0);
	CHECK(first.at("length") == 4800);
	CHECK(first.at("snapPoint") == 1000);
	const Json second = byId(project.at("audioEvents"), inserted.at("events").at(1));
	CHECK(second.at("track") == track);
	CHECK(second.at("clip") == b);
	CHECK(second.at("position") == 51800); // where the first ends: 47000 + 4800
	CHECK(second.at("length") == 9600);
	CHECK(second.at("snapPoint").is_null());
	const Json missing = byId(project.at("audioEvents"), inserted.at("events").at(2));
	CHECK(missing.at("track") == track);
	CHECK(missing.at("clip") == gone);
	CHECK(missing.at("position") == 61400);
	CHECK(missing.at("length") == 480);
	const Json pool = run(client, "pool.get");
	CHECK(byId(pool.at("clips"), a).at("used") == 1);
	CHECK(byId(pool.at("clips"), b).at("used") == 1);
	CHECK(byId(pool.at("clips"), gone).at("used") == 1);
	CHECK(steps(client) == beforeSteps + 1);

	run(client, "history.undo");
	project = run(client, "project.get");
	CHECK(project.at("audioEvents").empty());
	CHECK(historyPosition() == beforePosition);
	run(client, "history.redo");
	CHECK(run(client, "project.get").at("audioEvents").size() == 3);
	CHECK(historyPosition() == beforePosition + 1);
}

TEST_CASE("pool.insert starts new audio tracks and replaces a clip on shift-dropped events", "[integration]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	writeFile(dir.path() / "a.wav", 4800, 1, 48000.0);
	writeFile(dir.path() / "b.wav", 9600, 2, 48000.0);
	writeFile(dir.path() / "short.wav", 480, 1, 48000.0);
	const ObjectId a = run(client, "clip.add",
		{{"media", run(client, "media.add", {{"path", utf8(dir.path() / "a.wav")}}).at("media").at("id")}})
						   .at("clip")
						   .at("id")
						   .get<ObjectId>();
	const ObjectId b = run(client, "clip.add",
		{{"media", run(client, "media.add", {{"path", utf8(dir.path() / "b.wav")}}).at("media").at("id")}})
						   .at("clip")
						   .at("id")
						   .get<ObjectId>();
	const ObjectId shorter = run(client, "clip.add",
		{{"media", run(client, "media.add", {{"path", utf8(dir.path() / "short.wav")}}).at("media").at("id")}})
								 .at("clip")
								 .at("id")
								 .get<ObjectId>();
	run(client, "clip.set", {{"clip", a}, {"snapPoint", 1000}});
	run(client, "settings.set", {{"key", "editing.defaultTimeBase"}, {"value", "linear"}});

	// Each clip on a new track of its own, named after the clip, with its channels.
	const Json separate = run(client, "pool.insert", {{"clips", {a, b}}, {"position", 96000}, {"oneTrack", false}});
	REQUIRE(separate.at("tracks").size() == 2);
	REQUIRE(separate.at("events").size() == 2);
	Json project = run(client, "project.get");
	REQUIRE(project.at("tracks").size() == 2);
	CHECK(project.at("tracks")[0].at("name") == "a");
	CHECK(project.at("tracks")[1].at("name") == "b");
	const Json ea = byId(project.at("audioEvents"), separate.at("events").at(0));
	const Json eb = byId(project.at("audioEvents"), separate.at("events").at(1));
	CHECK(ea.at("track") == separate.at("tracks").at(0));
	CHECK(ea.at("position") == 95000);
	CHECK(eb.at("track") == separate.at("tracks").at(1));
	CHECK(eb.at("position") == 96000);
	run(client, "history.undo");
	project = run(client, "project.get");
	CHECK(project.at("tracks").empty());
	CHECK(project.at("audioEvents").empty());

	// All on one new track.
	const Json together = run(client, "pool.insert", {{"clips", {a, b}}, {"position", 48000}, {"oneTrack", true}});
	REQUIRE(together.at("tracks").size() == 1);
	project = run(client, "project.get");
	REQUIRE(project.at("tracks").size() == 1);
	CHECK(project.at("tracks")[0].at("id") == together.at("tracks").at(0));
	REQUIRE(project.at("audioEvents").size() == 2);
	for (const Json& event : project.at("audioEvents"))
		CHECK(event.at("track") == together.at("tracks").at(0));
	CHECK(byId(project.at("audioEvents"), together.at("events").at(0)).at("position") == 47000);
	CHECK(byId(project.at("audioEvents"), together.at("events").at(1)).at("position") == 51800);
	run(client, "history.undo");

	// With a track given and oneTrack false, the first clip goes on it and the other on a new track.
	const ObjectId track =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<ObjectId>();
	const Json split =
		run(client, "pool.insert", {{"clips", {a, b}}, {"track", track}, {"position", 4800}, {"oneTrack", false}});
	REQUIRE(split.at("tracks").size() == 1);
	project = run(client, "project.get");
	CHECK(byId(project.at("audioEvents"), split.at("events").at(0)).at("track") == track);
	CHECK(byId(project.at("audioEvents"), split.at("events").at(0)).at("position") == 3800);
	CHECK(byId(project.at("audioEvents"), split.at("events").at(1)).at("track") == split.at("tracks").at(0));
	CHECK(byId(project.at("audioEvents"), split.at("events").at(1)).at("position") == 4800);

	// A musical track takes its position in ticks, aligned at the clip's snap point.
	const ObjectId musical =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "musical"}}).at("track").at("id").get<ObjectId>();
	const Json onMusical = run(client, "pool.insert", {{"clips", {a}}, {"track", musical}, {"position", 48000}});
	const gnubase::time::TempoMap tempo(120.0);
	CHECK(byId(run(client, "project.get").at("audioEvents"), onMusical.at("events").at(0)).at("position") ==
		tempo.toTicks(47000, 48000.0));

	// Replacing an event's clip keeps its edits; a shorter new clip trims the event's length.
	const ObjectId event = run(client, "audioEvent.add",
		{{"track", track}, {"clip", a}, {"position", 96000}, {"offset", 100}, {"length", 3000}, {"volume", -3.0},
			{"mute", true}})
							   .at("event")
							   .at("id")
							   .get<ObjectId>();
	run(client, "pool.insert", {{"clips", {b}}, {"replace", event}});
	Json replaced = byId(run(client, "project.get").at("audioEvents"), event);
	CHECK(replaced.at("clip") == b);
	CHECK(replaced.at("position") == 96000);
	CHECK(replaced.at("offset") == 100);
	CHECK(replaced.at("length") == 3000);
	CHECK(replaced.at("volume") == -3.0);
	CHECK(replaced.at("mute") == true);
	run(client, "pool.insert", {{"clips", {shorter}}, {"replace", event}});
	replaced = byId(run(client, "project.get").at("audioEvents"), event);
	CHECK(replaced.at("clip") == shorter);
	CHECK(replaced.at("offset") == 100);
	CHECK(replaced.at("length") == 380);
	run(client, "history.undo");
	CHECK(byId(run(client, "project.get").at("audioEvents"), event).at("clip") == b);
	CHECK_THAT(reject(client, "pool.insert", {{"clips", {a, b}}, {"replace", event}}), ContainsSubstring("one clip"));
}

TEST_CASE("a clip's snap point survives saving and opening the project", "[integration]")
{
	SavedProject song;
	writeFile(song.library / "a.wav", 4800, 1);
	writeFile(song.library / "b.wav", 4800, 1);
	const uint64_t a = song.clip(song.library / "a.wav");
	const uint64_t b = song.clip(song.library / "b.wav");
	run(song.client, "clip.set", {{"clip", a}, {"snapPoint", 1000}});
	song.save();
	song.reopen();
	const Json clips = run(song.client, "pool.get").at("clips");
	CHECK(byId(clips, a).at("snapPoint") == 1000);
	CHECK(byId(clips, b).at("snapPoint").is_null());
}

TEST_CASE("pool.insert aligns the snap point of a clip with another sample rate or in musical mode", "[integration]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	writeFile(dir.path() / "slow.wav", 44100, 1, 44100.0);
	writeFile(dir.path() / "loop.wav", 48000, 1, 48000.0);
	const auto clipOf = [&](const char* file)
	{
		const Json media = run(client, "media.add", {{"path", utf8(dir.path() / file)}}).at("media");
		return run(client, "clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<ObjectId>();
	};
	const ObjectId slow = clipOf("slow.wav");
	const ObjectId loop = clipOf("loop.wav");
	run(client, "clip.set", {{"clip", slow}, {"snapPoint", 22050}}); // half a second in its own frames
	// A musical clip of 240 beats per minute: 24000 frames are two beats, one second at the project's 120.
	run(client, "clip.setWarp", {{"clip", loop}, {"musical", true}, {"tempo", 240}});
	run(client, "clip.set", {{"clip", loop}, {"snapPoint", 24000}});
	const ObjectId linear =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<ObjectId>();
	const ObjectId musical =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "musical"}}).at("track").at("id").get<ObjectId>();
	const gnubase::time::TempoMap tempo(120.0);
	const auto insert = [&](ObjectId clip, ObjectId track)
	{
		const Json inserted = run(client, "pool.insert", {{"clips", {clip}}, {"track", track}, {"position", 96000}});
		return byId(run(client, "project.get").at("audioEvents"), inserted.at("events").at(0));
	};

	// The snap point is half a second into the clip, 24000 project samples at 48 kHz, whatever the file's rate.
	CHECK(insert(slow, linear).at("position") == 96000 - 24000);
	CHECK(insert(slow, musical).at("position") == tempo.toTicks(96000 - 24000, 48000.0));
	// The musical clip's snap point is two beats in: it starts two beats before the position.
	const Json onLinear = insert(loop, linear);
	CHECK(onLinear.at("position") == 96000 - 48000);
	CHECK(onLinear.at("snapPoint") == 24000);
	const Json onMusical = insert(loop, musical);
	CHECK(onMusical.at("position") == tempo.toTicks(96000 - 48000, 48000.0));
	// Stretched to one and a half times its length (#2872), the snap point is three beats in.
	run(client, "event.resize",
		{{"events", {onLinear.at("id"), onMusical.at("id")}}, {"edge", "end"}, {"delta", 48000},
			{"mode", "timeStretch"}});
	REQUIRE(byId(run(client, "project.get").at("clips"), loop).at("warp").at("stretch") == 1.5);
	CHECK(insert(loop, linear).at("position") == 96000 - 72000);
	CHECK(insert(loop, musical).at("position") == tempo.toTicks(96000 - 72000, 48000.0));
}

TEST_CASE("audioEvent.add refuses a snap point outside the event", "[integration]")
{
	Engine engine;
	Client client(engine);
	const test::TempDir dir;
	writeFile(dir.path() / "a.wav", 4800, 1, 48000.0);
	const Json media = run(client, "media.add", {{"path", utf8(dir.path() / "a.wav")}}).at("media");
	const ObjectId clip = run(client, "clip.add", {{"media", media.at("id")}}).at("clip").at("id").get<ObjectId>();
	const ObjectId track = run(client, "track.add", {{"type", "audio"}}).at("track").at("id").get<ObjectId>();
	const Json base = {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 1000}, {"length", 2000}};
	const auto withSnap = [&base](int64_t snapPoint)
	{
		Json parameters = base;
		parameters["snapPoint"] = snapPoint;
		return parameters;
	};
	CHECK_THAT(reject(client, "audioEvent.add", withSnap(999)), ContainsSubstring("snapPoint"));
	CHECK_THAT(reject(client, "audioEvent.add", withSnap(3000)), ContainsSubstring("snapPoint"));
	CHECK(run(client, "project.get").at("audioEvents").empty());
	CHECK(run(client, "audioEvent.add", withSnap(1000)).at("event").at("snapPoint") == 1000);
	CHECK(run(client, "audioEvent.add", withSnap(2999)).at("event").at("snapPoint") == 2999);
}

TEST_CASE("archive picture copies keep edits made while the job runs", "[integration]")
{
	SavedProject song;
	fs::create_directories(song.library);
	const fs::path picture = song.library / "guitar.png";
	std::ofstream(picture) << "picture";
	const ObjectId track = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id").get<ObjectId>();
	run(song.client, "track.set", {{"track", track}, {"picture", utf8(picture)}});
	SECTION("picture changed")
	{
		const Json finished = test::whileHeld(song.engine, song.client, "media.prepareArchive", Json::object(),
			[&](uint64_t) { run(song.client, "track.set", {{"track", track}, {"picture", ""}}); });
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("changedTracks") == Json::array({track}));
		CHECK(finished.at("result").at("copied").empty());
		CHECK(run(song.client, "project.get").at("tracks").at(0).at("picture").get<std::string>().empty());
		CHECK(!fs::exists(song.folder / "Track Pictures" / "guitar.png"));
	}
	SECTION("one of two tracks changes")
	{
		const ObjectId shared = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id").get<ObjectId>();
		run(song.client, "track.set", {{"track", shared}, {"picture", utf8(picture)}});
		const Json finished = test::whileHeld(song.engine, song.client, "media.prepareArchive", Json::object(),
			[&](uint64_t) { run(song.client, "track.set", {{"track", track}, {"picture", ""}}); });
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("changedTracks") == Json::array({track}));
		REQUIRE(finished.at("result").at("copied").size() == 1);
		CHECK(finished.at("result").at("copied").at(0).at("tracks") == Json::array({shared}));
		CHECK(test::readText(song.folder / "Track Pictures" / "guitar.png") == "picture");
	}
	SECTION("track removed")
	{
		const Json finished = test::whileHeld(song.engine, song.client, "media.prepareArchive", Json::object(),
			[&](uint64_t) { run(song.client, "track.remove", {{"track", track}}); });
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("changedTracks") == Json::array({track}));
		CHECK(!fs::exists(song.folder / "Track Pictures" / "guitar.png"));
	}
	SECTION("cancelled")
	{
		const Json before = run(song.client, "project.get");
		const Json finished = test::whileHeld(song.engine, song.client, "media.prepareArchive", Json::object(),
			[&](uint64_t job) { run(song.client, "job.cancel", {{"job", job}}); });
		CHECK(finished.at("state") == "cancelled");
		CHECK(run(song.client, "project.get") == before);
		CHECK(!fs::exists(song.folder / "Track Pictures" / "guitar.png"));
	}

	SECTION("another project opened")
	{
		const Json finished = test::whileHeld(
			song.engine, song.client, "media.prepareArchive", Json::object(), [&](uint64_t) { song.reopen(); });
		REQUIRE(finished.at("state") == "done");
		CHECK(finished.at("result").at("changedTracks") == Json::array({track}));
		CHECK(!run(song.client, "project.revision").at("modified").get<bool>());
		CHECK(!fs::exists(song.folder / "Track Pictures" / "guitar.png"));
	}
	SECTION("saved in another folder")
	{
		const fs::path moved = song.dir.path() / "other" / "Song.dawproject";
		fs::create_directories(moved.parent_path());
		const Json finished = test::whileHeld(song.engine, song.client, "media.prepareArchive", Json::object(),
			[&](uint64_t) { run(song.client, "project.save", {{"path", utf8(moved)}, {"embedMedia", false}}); });
		REQUIRE(finished.at("state") == "done");
		CHECK(run(song.client, "project.get").at("tracks").at(0).at("picture") ==
			utf8(moved.parent_path() / "Track Pictures" / "guitar.png"));
		CHECK(!fs::exists(song.folder / "Track Pictures" / "guitar.png"));
	}
}

TEST_CASE("track picture relinking checks its source and destination before applying", "[integration]")
{
	SavedProject song;
	fs::create_directories(song.library);
	const fs::path original = song.library / "original.png";
	const fs::path copy = song.library / "copy.png";
	std::ofstream(original) << "original";
	std::ofstream(copy) << "copy";
	const ObjectId track = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id").get<ObjectId>();
	run(song.client, "track.set", {{"track", track}, {"picture", utf8(original)}});
	Json entry = {{"track", track}, {"from", utf8(original)}, {"path", utf8(copy)}};
	Json parameters = {{"files", Json::array({entry})}};
	bool applies = false;
	SECTION("matching source")
	{
		applies = true;
	}
	SECTION("changed source")
	{
		parameters["files"][0]["from"] = "elsewhere.png";
	}
	SECTION("unknown track")
	{
		parameters["files"][0]["track"] = 999999;
	}
	SECTION("missing destination")
	{
		fs::remove(copy);
	}
	SECTION("directory destination")
	{
		fs::remove(copy);
		fs::create_directory(copy);
	}
	SECTION("unreadable destination")
	{
		const test::Unreadable locked(copy);
		if (!locked.active())
			SKIP("the file system cannot prevent this file from being read");
		const Json result = run(song.client, "track.relinkPicture", parameters);
		CHECK(result.at("skipped") == Json::array({track}));
		CHECK(run(song.client, "project.get").at("tracks").at(0).at("picture") == utf8(original));
		return;
	}

	SECTION("another project")
	{
		parameters["project"] = run(song.client, "project.revision").at("project").get<uint64_t>() + 1;
	}
	SECTION("empty destination refuses the whole edit")
	{
		entry["path"] = "";
		parameters["files"].push_back(entry);
		const Json before = run(song.client, "project.get");
		CHECK_THAT(reject(song.client, "track.relinkPicture", parameters), ContainsSubstring("empty"));
		CHECK(run(song.client, "project.get") == before);
		return;
	}
	const Json before = run(song.client, "project.get");
	const Json result = run(song.client, "track.relinkPicture", parameters);
	CHECK(result.at(applies ? "relinked" : "skipped") == Json::array({parameters["files"][0]["track"]}));
	CHECK(result.at(applies ? "skipped" : "relinked").empty());
	CHECK(run(song.client, "project.get").at("tracks").at(0).at("picture") == utf8(applies ? copy : original));
	if (applies)
	{
		run(song.client, "history.undo");
		CHECK(run(song.client, "project.get") == before);
		run(song.client, "history.redo");
		CHECK(run(song.client, "project.get").at("tracks").at(0).at("picture") == utf8(copy));
	}
}

TEST_CASE("clip.set renames the clip's file in the project folder, and undo and redo rename it again", "[integration]")
{
	// #2892, reference manual p. 745.
	SavedProject song;
	writeFile(song.media / "take_01.wav", 48000);
	const uint64_t take = song.clip(song.media / "take_01.wav");
	const Json track = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id");
	run(song.client, "audioEvent.add", {{"track", track}, {"clip", take}, {"position", 0}});
	song.settle();
	REQUIRE(fs::exists(song.media / "take_01.wav.gbpeaks"));
	song.save();
	const size_t undoSteps = steps(song.client);

	run(song.client, "clip.set", {{"clip", take}, {"name", "Lead: Vox"}});
	const fs::path renamed = song.media / "Lead_ Vox.wav";
	CHECK(song.pathOf(take) == renamed);
	CHECK(fs::exists(renamed));
	CHECK(fs::exists(song.media / "Lead_ Vox.wav.gbpeaks"));
	CHECK(!fs::exists(song.media / "take_01.wav"));
	CHECK(!fs::exists(song.media / "take_01.wav.gbpeaks"));
	CHECK(steps(song.client) == undoSteps + 1);
	run(song.client, "history.undo");
	CHECK(song.pathOf(take) == song.media / "take_01.wav");
	CHECK(fs::exists(song.media / "take_01.wav"));
	CHECK(!fs::exists(renamed));
	run(song.client, "history.redo");
	CHECK(song.pathOf(take) == renamed);
	CHECK(fs::exists(renamed));

	// The saved project finds it.
	song.save();
	song.reopen();
	const Json clip = byId(run(song.client, "pool.get").at("clips"), take);
	CHECK(clip.at("missing") == false);
	CHECK(clip.at("name") == "Lead: Vox");
	CHECK(song.pathOf(take) == renamed);
}

TEST_CASE("clip.set gives a renamed file a free name, and its own name in other letters", "[integration]")
{
	SavedProject song;
	writeFile(song.media / "take.wav", 480);
	writeFile(song.media / "Kick.wav", 240); // not in the project
	const uint64_t take = song.clip(song.media / "take.wav");
	song.settle();
	run(song.client, "clip.set", {{"clip", take}, {"name", "Kick"}});
	CHECK(song.pathOf(take) == song.media / "Kick-2.wav");
	CHECK(fs::file_size(song.media / "Kick.wav") < fs::file_size(song.media / "Kick-2.wav"));
	run(song.client, "clip.set", {{"clip", take}, {"name", "Snare.WAV"}}); // typed with the extension
	CHECK(song.pathOf(take) == song.media / "Snare.wav");
	run(song.client, "clip.set", {{"clip", take}, {"name", "snare"}});
	CHECK(song.pathOf(take) == song.media / "snare.wav");
	CHECK(filesIn(song.media) == 2);
	// Moving it into a folder renames nothing.
	const Json folder = run(song.client, "poolFolder.add").at("folder").at("id");
	run(song.client, "clip.set", {{"clip", take}, {"folder", folder}});
	CHECK(song.pathOf(take) == song.media / "snare.wav");
	run(song.client, "history.undo", {{"steps", 5}});
	CHECK(song.pathOf(take) == song.media / "take.wav");
	CHECK(fs::exists(song.media / "take.wav"));
}

TEST_CASE("clip.set keeps the names of external and shared files", "[integration]")
{
	SavedProject song;
	const auto rename = [&song](uint64_t clip, const std::string& name)
	{
		const fs::path before = song.pathOf(clip);
		run(song.client, "clip.set", {{"clip", clip}, {"name", name}});
		CHECK(byId(run(song.client, "pool.get").at("clips"), clip).at("name") == name);
		CHECK(song.pathOf(clip) == before);
		CHECK(fs::exists(before));
	};
	writeFile(song.library / "outside.wav", 480);
	rename(song.clip(song.library / "outside.wav"), "External");

	writeFile(song.media / "shared.wav", 480);
	const uint64_t shared = song.clip(song.media / "shared.wav");
	run(song.client, "clip.add", {{"media", song.mediaOf(shared)}});
	rename(shared, "Two clips");

	writeFile(song.media / "twice.wav", 480);
	const uint64_t twice = song.clip(song.media / "twice.wav");
	song.clip(song.media / "twice.wav"); // another media file of the pool, the same on the disk
	rename(twice, "Two media files");

	// A project that has no file and wasn't made in a folder has no project folder.
	Engine engine;
	Client client(engine);
	const Json media = run(client, "media.add", {{"path", utf8(song.library / "outside.wav")}}).at("media").at("id");
	const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
	run(client, "clip.set", {{"clip", clip}, {"name", "Unsaved"}});
	CHECK(fs::exists(song.library / "outside.wav"));
}

TEST_CASE("clip.set refuses a name when the file is missing or can't be renamed", "[integration]")
{
	SavedProject song;
	writeFile(song.media / "take.wav", 480);
	writeFile(song.media / "gone.wav", 480);
	const uint64_t take = song.clip(song.media / "take.wav");
	const uint64_t gone = song.clip(song.media / "gone.wav");
	song.settle();
	fs::remove(song.media / "gone.wav");
	const Json before = run(song.client, "project.get");
	CHECK_THAT(reject(song.client, "clip.set", {{"clip", gone}, {"name", "Vox"}}), ContainsSubstring("is missing"));
	// No file system has names this long.
	CHECK_THAT(reject(song.client, "clip.set", {{"clip", take}, {"name", std::string(400, 'x')}}),
		ContainsSubstring("can't rename"));
#ifdef _WIN32
	{
		// Open in an application that shares it with no one.
		std::FILE* locked = _wfsopen((song.media / "take.wav").c_str(), L"rb", _SH_DENYRW);
		REQUIRE(locked != nullptr);
		CHECK_THAT(reject(song.client, "clip.set", {{"clip", take}, {"name", "Vox"}}), ContainsSubstring("take.wav"));
		std::fclose(locked);
	}
#endif
	// A transaction that fails after the rename takes it back.
	reject(song.client, "history.transaction",
		{{"description", "Rename"},
			{"commands",
				{{{"command", "clip.set"}, {"parameters", {{"clip", take}, {"name", "Vox"}}}},
					{{"command", "clip.set"}, {"parameters", {{"clip", 9999}, {"name", "Vox"}}}}}}});
	CHECK(run(song.client, "project.get") == before);
	CHECK(fs::exists(song.media / "take.wav"));
	CHECK(filesIn(song.media) == 1);
}

TEST_CASE("undoing a clip's rename leaves the file its name when another took the old one", "[integration]")
{
	SavedProject song;
	writeFile(song.media / "take.wav", 480);
	const uint64_t take = song.clip(song.media / "take.wav");
	song.settle();
	run(song.client, "clip.set", {{"clip", take}, {"name", "Vox"}});
	run(song.client, "clip.set", {{"clip", take}, {"name", "Lead"}});
	writeFile(song.media / "take.wav", 240); // a new recording, for example
	const uint64_t next = song.clip(song.media / "take.wav");
	song.settle();
	run(song.client, "history.undo", {{"steps", 4}});
	CHECK(byId(run(song.client, "pool.get").at("clips"), take).at("name") == "take");
	CHECK(song.pathOf(take) == song.media / "Vox.wav");
	CHECK(fs::exists(song.media / "Vox.wav"));
	run(song.client, "history.redo", {{"steps", 4}});
	CHECK(song.pathOf(take) == song.media / "Lead.wav");
	CHECK(song.pathOf(next) == song.media / "take.wav");
	CHECK(fs::exists(song.media / "Lead.wav"));
	CHECK(filesIn(song.media) == 2);
}

TEST_CASE("closing a project without saving gives renamed files their saved names back", "[integration]")
{
	SavedProject song;
	writeFile(song.media / "a.wav", 480);
	writeFile(song.media / "b.wav", 960);
	const uint64_t a = song.clip(song.media / "a.wav");
	const uint64_t b = song.clip(song.media / "b.wav");
	song.settle();
	song.save();
	// a gets b's name, so b has to get it back first.
	run(song.client, "clip.set", {{"clip", b}, {"name", "c"}});
	run(song.client, "clip.set", {{"clip", a}, {"name", "b"}});
	REQUIRE(song.pathOf(a) == song.media / "b.wav");
	writeFile(song.media / "new.wav", 240);
	const uint64_t added = song.clip(song.media / "new.wav");
	song.settle();
	run(song.client, "clip.set", {{"clip", added}, {"name", "Take"}});
	// A file recorded since the save isn't in the saved project: it is a new file under its new name.
	CHECK(run(song.client, "project.newFiles").at("files") == Json::array({utf8(song.media / "Take.wav")}));

	const Json reverted = run(song.client, "project.revert", {{"deleteNewFiles", true}});
	CHECK(reverted.at("deleted") == Json::array({utf8(song.media / "Take.wav")}));
	for (const auto& [clip, name] : {std::pair{a, "a"}, std::pair{b, "b"}})
	{
		const Json found = byId(run(song.client, "pool.get").at("clips"), clip);
		CHECK(found.at("name") == name);
		CHECK(found.at("missing") == false);
	}
	CHECK(byId(run(song.client, "pool.get").at("clips"), b).at("length") == 960);
	CHECK(filesIn(song.media) == 2);
}

TEST_CASE("closing without saving gives a file its name back that a new recording took", "[integration]")
{
	SavedProject song;
	writeFile(song.media / "Vocals.wav", 480);
	const uint64_t vocals = song.clip(song.media / "Vocals.wav");
	song.settle();
	song.save();
	run(song.client, "clip.set", {{"clip", vocals}, {"name", "Good"}});
	writeFile(song.media / "Vocals.wav", 240);
	const uint64_t take = song.clip(song.media / "Vocals.wav");
	song.settle();
	const std::string created = utf8(song.media / "Vocals.wav");
	const std::string moved = utf8(song.media / "Vocals-2.wav");
	CHECK(run(song.client, "project.newFiles").at("files") == Json::array({created}));
	const auto lengthOf = [&song](uint64_t clip)
	{
		const Json found = byId(run(song.client, "pool.get").at("clips"), clip);
		CHECK(found.at("missing") == false);
		return framesOf(fs::u8path(found.at("path").get<std::string>()));
	};

	SECTION("Revert that keeps the new files")
	{
		CHECK(run(song.client, "project.revert").at("deleted").empty());
		CHECK(lengthOf(vocals) == 480);
		CHECK(framesOf(fs::u8path(moved)) == 240);
		CHECK(filesIn(song.media) == 2);
	}
	SECTION("Revert that deletes them")
	{
		const Json reverted =
			run(song.client, "project.revert", {{"deleteNewFiles", true}, {"files", Json::array({created})}});
		CHECK(reverted.at("deleted") == Json::array({moved}));
		CHECK(reverted.at("failed").empty());
		CHECK(lengthOf(vocals) == 480);
		CHECK(filesIn(song.media) == 1);
	}
	SECTION("another project")
	{
		song.reopen();
		CHECK(song.pathOf(vocals) == song.media / "Vocals.wav");
		CHECK(lengthOf(vocals) == 480);
	}
	SECTION("an auto save, which has the files under their new names")
	{
		const Json saved = run(song.client, "project.autoSave").at("file");
		run(song.client, "project.load", {{"path", saved}});
		CHECK(song.pathOf(vocals) == song.media / "Good.wav");
		CHECK(lengthOf(vocals) == 480);
		CHECK(song.pathOf(take) == song.media / "Vocals.wav");
		CHECK(lengthOf(take) == 240);
	}
}

TEST_CASE("closing without saving gives clips that swapped names their files back", "[integration]")
{
	SavedProject song;
	writeFile(song.media / "a.wav", 480);
	writeFile(song.media / "b.wav", 960);
	const uint64_t a = song.clip(song.media / "a.wav");
	const uint64_t b = song.clip(song.media / "b.wav");
	song.settle();
	song.save();
	for (const auto& [clip, name] : {std::pair{b, "c"}, std::pair{a, "b"}, std::pair{b, "a"}})
		run(song.client, "clip.set", {{"clip", clip}, {"name", name}});
	REQUIRE(song.pathOf(a) == song.media / "b.wav");
	REQUIRE(song.pathOf(b) == song.media / "a.wav");
	run(song.client, "project.revert");
	CHECK(song.pathOf(a) == song.media / "a.wav");
	CHECK(song.pathOf(b) == song.media / "b.wav");
	CHECK(framesOf(song.media / "a.wav") == 480);
	CHECK(framesOf(song.media / "b.wav") == 960);
	CHECK(filesIn(song.media) == 2);
}

TEST_CASE("closing without saving gives a file renamed to other letters its saved ones back", "[integration]")
{
	SavedProject song;
	writeFile(song.media / "snare.wav", 480);
	const uint64_t snare = song.clip(song.media / "snare.wav");
	song.settle();
	song.save();
	const auto onDisk = [&song](const std::string& name)
	{
		return std::any_of(fs::directory_iterator(song.media), fs::directory_iterator(),
			[&name](const fs::directory_entry& entry) { return utf8(entry.path().filename()) == name; });
	};
	run(song.client, "clip.set", {{"clip", snare}, {"name", "Snare"}});
	REQUIRE(onDisk("Snare.wav"));
	run(song.client, "project.revert");
	CHECK(onDisk("snare.wav"));
	CHECK(byId(run(song.client, "pool.get").at("clips"), snare).at("missing") == false);
}

TEST_CASE("a project with renamed files can't close while an export reads them", "[integration]")
{
	SavedProject song;
	run(song.client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	writeFile(song.media / "take.wav", 48000);
	const uint64_t take = song.clip(song.media / "take.wav");
	const Json track = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id");
	run(song.client, "audioEvent.add", {{"track", track}, {"clip", take}, {"position", 0}});
	song.settle();
	song.save();
	run(song.client, "clip.set", {{"clip", take}, {"name", "Vox"}});
	const Json before = run(song.client, "project.get");
	const Json finished = test::whileHeld(song.engine, song.client, "mixdown.export",
		{{"folder", utf8(song.dir.path() / "export")}, {"name", "mix"}, {"start", 0}, {"end", 48000},
			{"sampleFormat", "float32"}},
		[&](uint64_t /*job*/)
		{
			const std::string why = "while mixdown.export reads";
			CHECK_THAT(reject(song.client, "project.revert", Json::object()), ContainsSubstring(why));
			CHECK_THAT(reject(song.client, "project.load", {{"path", utf8(song.file)}}), ContainsSubstring(why));
			CHECK_THAT(reject(song.client, "project.new", Json::object()), ContainsSubstring(why));
			// Nor does a backup open itself, which only leaves itself out.
			const Json backup = runJob(
				song.client, "project.backup", {{"folder", utf8(song.dir.path() / "backup")}, {"activate", true}});
			CHECK(backup.at("activated") == false);
			CHECK_THAT(backup.at("activationError").get<std::string>(), ContainsSubstring(why));
			CHECK(run(song.client, "project.get") == before);
			CHECK(fs::exists(song.media / "Vox.wav"));
		});
	REQUIRE(finished.at("state") == "done");
	const auto reader = AudioFileReader::open(finished.at("result").at("files").at(0).at("path").get<std::string>());
	std::vector<float> samples(static_cast<size_t>(reader->info().channels) * 48000);
	reader->read(samples.data(), 48000);
	CHECK(std::abs(samples.at(samples.size() / 2)) > 0.01F); // not silent
	run(song.client, "project.revert");
	CHECK(song.pathOf(take) == song.media / "take.wav");
	CHECK(fs::exists(song.media / "take.wav"));
}

TEST_CASE("a project with renamed files can't close while a job writes files", "[integration]")
{
	// The job removes its file by name when the project closed before it was done, and that name can be a saved one.
	SavedProject song;
	writeFile(song.media / "take.wav", 4800);
	writeFile(song.media / "other.wav", 9600);
	writeFile(song.library / "import.wav", 480, 2, 44100.0);
	const uint64_t take = song.clip(song.media / "take.wav");
	const uint64_t other = song.clip(song.media / "other.wav");
	const uint64_t track = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	const Json event =
		run(song.client, "audioEvent.add", {{"track", track}, {"clip", other}, {"position", 0}}).at("event").at("id");
	test::Audio tone;
	for (int i = 0; i < 9600; ++i)
		tone.samples.push_back(static_cast<float>(0.5 * std::sin(0.03 * i)));
	test::writeWav(song.library / "tone.wav", tone);
	const Json sung = run(song.client, "audioEvent.add",
		{{"track", track}, {"clip", song.clip(song.library / "tone.wav")}, {"position", 48000}})
						  .at("event")
						  .at("id");
	const Json gain = {{"type", "gain"}, {"settings", {{"gain", -6}}}};
	Json process = gain;
	process["clip"] = take;
	test::waitForJob(song.client, run(song.client, "clip.addProcess", process).at("job").at("id").get<uint64_t>());
	REQUIRE(song.pathOf(take) == song.media / "Processed.wav");
	song.settle();
	song.save();

	const auto refusedDuring = [&](const std::string& command, const Json& parameters, const std::string& kind)
	{
		CAPTURE(kind);
		run(song.client, "clip.set", {{"clip", take}, {"name", "Vox"}});
		REQUIRE(song.pathOf(take) == song.media / "Vox.wav");
		test::HeldJob held(song.engine, kind); // clip.addProcess starts a clip.process job
		const auto job = run(song.client, command, parameters).at("job").at("id").get<uint64_t>();
		REQUIRE(held.waitUntilHeld());
		const std::string why = "while " + kind + " writes files";
		CHECK_THAT(reject(song.client, "project.revert", Json::object()), ContainsSubstring(why));
		CHECK_THAT(reject(song.client, "project.load", {{"path", utf8(song.file)}}), ContainsSubstring(why));
		CHECK_THAT(reject(song.client, "project.new", Json::object()), ContainsSubstring(why));
		CHECK(song.pathOf(take) == song.media / "Vox.wav");
		CHECK(fs::exists(song.media / "Vox.wav"));
		REQUIRE(held.release());
		const Json finished = test::waitForJob(song.client, job);
		CHECK(finished.at("state") == "done");
		song.settle();
		run(song.client, "project.revert", {{"deleteNewFiles", true}});
		CHECK(song.pathOf(take) == song.media / "Processed.wav");
		CHECK(framesOf(song.media / "Processed.wav") == 4800);
		CHECK(filesIn(song.media) == 3);
	};

	process["clip"] = other;
	refusedDuring("clip.addProcess", process, "clip.process"); // its Processed.wav makes way for the saved one
	refusedDuring("sampleEditor.process",
		{{"event", event}, {"operation", "insertSilence"}, {"start", 0}, {"end", 480}}, "sampleEditor.process");
	refusedDuring("event.generateHarmonyVoices", {{"event", sung}, {"voices", 1}}, "event.generateHarmonyVoices");
	refusedDuring("audioFile.import",
		{{"files", {utf8(song.library / "import.wav")}}, {"clipsOnly", true}, {"convert", true}}, "audioFile.import");
	refusedDuring("media.convert",
		{{"media", song.mediaOf(other)}, {"path", utf8(song.media / "Converted.wav")}, {"sampleRate", 44100}},
		"media.convert");
}

TEST_CASE("a project with renamed files can't close while a recording runs", "[integration]")
{
	SavedProject song;
	run(song.client, "audio.setDevice", {{"blockSize", 64}});
	writeFile(song.media / "Vocals.wav", 480);
	const uint64_t vocals = song.clip(song.media / "Vocals.wav");
	const Json added = run(song.client, "track.add", {{"type", "audio"}, {"name", "Vocals"}});
	run(song.client, "channel.set", {{"channel", added.at("channel").at("id")}, {"recordEnable", true}});
	song.settle();
	song.save();
	run(song.client, "clip.set", {{"clip", vocals}, {"name", "Good"}});
	const auto refused = [&song]
	{
		CHECK_THAT(reject(song.client, "project.revert", Json::object()), ContainsSubstring("while a recording runs"));
		CHECK(fs::exists(song.media / "Good.wav"));
	};
	const auto waitUntil = [](const auto& done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (!done() && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		REQUIRE(done());
	};
	run(song.client, "transport.record");
	refused();
	run(song.client, "audio.render", {{"frames", 4800}});
	waitUntil([&song] { return !run(song.client, "recording.get").at("tracks").empty(); });
	REQUIRE(fs::exists(song.media / "Vocals.wav")); // the new take has the saved name
	// The file stays open until the input still on its way has come in.
	REQUIRE(run(song.client, "transport.stop").at("recording") == false);
	refused();
	run(song.client, "audio.render", {{"frames", 640}});
	waitUntil([&song] { return run(song.client, "project.get").at("clips").size() == 2; });
	song.settle();
	run(song.client, "project.revert");
	CHECK(song.pathOf(vocals) == song.media / "Vocals.wav");
	CHECK(framesOf(song.media / "Vocals.wav") == 480);
	CHECK(framesOf(song.media / "Vocals-2.wav") == 4800);
}

TEST_CASE(
	"a backup that opens itself gives the renamed files of the project it replaces their names back", "[integration]")
{
	SavedProject song;
	writeFile(song.media / "take.wav", 480);
	const uint64_t take = song.clip(song.media / "take.wav");
	song.settle();
	song.save();
	run(song.client, "clip.set", {{"clip", take}, {"name", "Vox"}});
	const Json backup =
		runJob(song.client, "project.backup", {{"folder", utf8(song.dir.path() / "backup")}, {"activate", true}});
	CHECK(backup.at("activationError") == nullptr);
	CHECK(backup.at("activated") == true);
	CHECK(fs::exists(song.media / "take.wav"));
	CHECK(!fs::exists(song.media / "Vox.wav"));
	CHECK(byId(run(song.client, "pool.get").at("clips"), take).at("missing") == false);
}

TEST_CASE("pool.trash moves clips into the Trash folder and clip.set takes them out again", "[integration]")
{
	// #2890, reference manual pp. 740, 747.
	SavedProject song;
	writeFile(song.media / "kick.wav", 480);
	writeFile(song.media / "snare.wav", 480);
	const uint64_t kick = song.clip(song.media / "kick.wav");
	const uint64_t snare = song.clip(song.media / "snare.wav");
	const auto inTrash = [&song](uint64_t clip)
	{ return byId(run(song.client, "pool.get").at("clips"), clip).at("trash").get<bool>(); };
	const Json folder = run(song.client, "poolFolder.add", {{"name", "Drums"}}).at("folder").at("id");
	run(song.client, "clip.set", {{"clip", kick}, {"folder", folder}});
	const Json track = run(song.client, "track.add", {{"type", "audio"}}).at("track").at("id");
	run(song.client, "audioEvent.add", {{"track", track}, {"clip", snare}, {"position", 0}});
	const Json before = run(song.client, "project.get");

	CHECK_THAT(reject(song.client, "pool.trash", {{"clips", {kick, snare}}}), ContainsSubstring("\"snare\" is used"));
	CHECK_THAT(reject(song.client, "clip.set", {{"clip", snare}, {"trash", true}}), ContainsSubstring("in use"));
	CHECK(run(song.client, "project.get") == before);
	const Json trashed = run(song.client, "pool.trash", {{"clips", {kick, snare}}, {"withEvents", true}});
	CHECK(trashed.at("clips") == Json::array({kick, snare}));
	CHECK(trashed.at("media").empty());
	CHECK(trashed.at("events").size() == 1);
	CHECK(inTrash(kick));
	CHECK(inTrash(snare));
	CHECK(run(song.client, "history.get").at("steps").back().at("action") == "Move to Trash");
	CHECK(fs::exists(song.media / "kick.wav"));
	run(song.client, "history.undo");
	CHECK(run(song.client, "project.get") == before);
	run(song.client, "history.redo");

	// Remove Unused Media leaves the Trash alone, the project file keeps it, and a clip taken out has its folder.
	CHECK(run(song.client, "pool.removeUnused").at("clips").empty());
	song.save();
	song.reopen();
	CHECK(inTrash(kick));
	run(song.client, "clip.set", {{"clip", kick}, {"trash", false}});
	CHECK(!inTrash(kick));
	CHECK(byId(run(song.client, "pool.get").at("clips"), kick).at("folder") == folder);
}

TEST_CASE("media.emptyTrash deletes the files of trashed clips and clears the undo history", "[integration]")
{
	SavedProject song;
	writeFile(song.media / "kick.wav", 480);
	writeFile(song.media / "snare.wav", 480);
	writeFile(song.library / "outside.wav", 480);
	const uint64_t kick = song.clip(song.media / "kick.wav");
	const uint64_t snare = song.clip(song.media / "snare.wav");
	const uint64_t outside = song.clip(song.library / "outside.wav");
	song.settle();
	REQUIRE(fs::exists(song.media / "kick.wav.gbpeaks"));
	CHECK(run(song.client, "media.emptyTrash").at("clips").empty());
	CHECK(steps(song.client) > 0); // nothing to delete keeps the history

	const std::uintmax_t size = fs::file_size(song.media / "kick.wav");
	run(song.client, "pool.trash", {{"clips", {kick, outside}}});
	const Json before = run(song.client, "project.get");
	const Json listed = run(song.client, "media.emptyTrash", {{"dryRun", true}});
	CHECK(listed.at("clips") == Json::array({kick, outside}));
	CHECK(listed.at("files") == Json::array({utf8(song.media / "kick.wav")}));
	CHECK(listed.at("size") == size);
	CHECK(run(song.client, "project.get") == before);
	CHECK(fs::exists(song.media / "kick.wav"));

	CHECK(run(song.client, "media.emptyTrash") == listed);
	CHECK(!fs::exists(song.media / "kick.wav"));
	CHECK(!fs::exists(song.media / "kick.wav.gbpeaks"));
	CHECK(fs::exists(song.media / "snare.wav"));
	CHECK(fs::exists(song.library / "outside.wav")); // only leaves the pool
	const Json pool = run(song.client, "pool.get");
	REQUIRE(pool.at("clips").size() == 1);
	CHECK(pool.at("clips")[0].at("id") == snare);
	CHECK(pool.at("audioFiles") == 1);
	CHECK(steps(song.client) == 0);
	CHECK(run(song.client, "project.revision").at("modified") == true);
	// It can't be undone, so no transaction has it.
	CHECK_THAT(reject(song.client, "history.transaction",
				   {{"description", "Empty"}, {"commands", {{{"command", "media.emptyTrash"}}}}}),
		ContainsSubstring("can't be part of a transaction"));
}

TEST_CASE("media.emptyTrash keeps every file that something else uses", "[integration]")
{
	SavedProject song;
	const auto trash = [&song](const std::string& name)
	{
		writeFile(song.media / (name + ".wav"), 48000);
		const uint64_t clip = song.clip(song.media / (name + ".wav"));
		run(song.client, "pool.trash", {{"clips", {clip}}});
		return clip;
	};
	const auto kept = [&song](const Json& clips)
	{
		song.settle();
		const Json emptied = run(song.client, "media.emptyTrash");
		CHECK(emptied.at("files").empty());
		CHECK(emptied.at("kept") == clips);
		CHECK(filesIn(song.media) == 1);
	};

	SECTION("another clip")
	{
		const uint64_t clip = trash("take");
		run(song.client, "clip.add", {{"media", song.mediaOf(clip)}});
		kept(Json::array());
	}
	SECTION("another media file of the pool that is the same file")
	{
		trash("take");
		song.clip(song.media / "take.wav");
		kept(Json::array());
	}
	SECTION("an audio event")
	{
		const uint64_t clip = trash("take");
		run(song.client, "pool.insert", {{"clips", {clip}}, {"position", 0}});
		kept(Json::array({clip}));
	}
	SECTION("an event of an inactive track version")
	{
		const uint64_t clip = trash("take");
		const Json track = run(song.client, "pool.insert", {{"clips", {clip}}, {"position", 0}}).at("tracks").at(0);
		run(song.client, "trackVersion.add", {{"tracks", {track}}});
		REQUIRE(run(song.client, "project.get").at("audioEvents").empty());
		kept(Json::array({clip}));
	}
	SECTION("a sampler track")
	{
		const uint64_t clip = trash("take");
		run(song.client, "sampler.create", {{"clip", clip}, {"name", "Keys"}});
		kept(Json::array({clip}));
	}
	SECTION("a drum pad")
	{
		const uint64_t clip = trash("take");
		const Json drums = run(song.client, "drum.create", {{"name", "Kit"}}).at("track").at("id");
		run(song.client, "drum.loadPad", {{"track", drums}, {"pad", 36}, {"clip", clip}});
		kept(Json::array({clip}));
	}
}

TEST_CASE("media.emptyTrash keeps the source file of a processed clip", "[integration]")
{
	SavedProject song;
	writeFile(song.media / "take.wav", 4800);
	const uint64_t take = song.clip(song.media / "take.wav");
	const uint64_t processed =
		run(song.client, "clip.add", {{"media", song.mediaOf(take)}}).at("clip").at("id").get<uint64_t>();
	const Json job =
		run(song.client, "clip.addProcess", {{"clip", processed}, {"type", "gain"}, {"settings", {{"gain", -6}}}})
			.at("job");
	REQUIRE(test::waitForJob(song.client, job.at("id").get<uint64_t>()).at("state") == "done");
	REQUIRE(song.mediaOf(processed) != song.mediaOf(take));
	song.settle();
	run(song.client, "pool.trash", {{"clips", {take}}});
	CHECK(run(song.client, "media.emptyTrash").at("files").empty());
	CHECK(fs::exists(song.media / "take.wav"));
	// With the processed clip its rendered file goes too, and the source.
	run(song.client, "pool.trash", {{"clips", {processed}}});
	song.settle();
	CHECK(run(song.client, "media.emptyTrash").at("files").size() == 2);
	CHECK(filesIn(song.media) == 0);
}

#ifdef _WIN32
TEST_CASE("media.emptyTrash keeps a clip in the Trash whose file can't be deleted", "[integration]")
{
	SavedProject song;
	writeFile(song.media / "take.wav", 480);
	const uint64_t take = song.clip(song.media / "take.wav");
	run(song.client, "pool.trash", {{"clips", {take}}});
	song.settle();
	std::FILE* locked = _wfsopen((song.media / "take.wav").c_str(), L"rb", _SH_DENYNO);
	REQUIRE(locked != nullptr);
	const Json emptied = run(song.client, "media.emptyTrash");
	std::fclose(locked);
	CHECK(emptied.at("failed") == Json::array({utf8(song.media / "take.wav")}));
	CHECK(emptied.at("clips").empty());
	CHECK(steps(song.client) > 0);
	CHECK(run(song.client, "media.emptyTrash").at("clips") == Json::array({take}));
	CHECK(!fs::exists(song.media / "take.wav"));
}
#endif

TEST_CASE("files are neither renamed nor deleted while a backup reads them", "[integration]")
{
	SavedProject song;
	writeFile(song.media / "kick.wav", 480);
	writeFile(song.media / "snare.wav", 480);
	const uint64_t kick = song.clip(song.media / "kick.wav");
	const uint64_t snare = song.clip(song.media / "snare.wav");
	song.settle();
	run(song.client, "pool.trash", {{"clips", {snare}}});
	run(song.client, "clip.set", {{"clip", kick}, {"name", "Low"}});
	const Json finished =
		test::whileHeld(song.engine, song.client, "project.backup", {{"folder", utf8(song.dir.path() / "backup")}},
			[&](uint64_t /*job*/)
			{
				CHECK_THAT(reject(song.client, "clip.set", {{"clip", kick}, {"name", "High"}}),
					ContainsSubstring("while project.backup reads"));
				CHECK_THAT(reject(song.client, "media.emptyTrash", Json::object()),
					ContainsSubstring("while project.backup reads"));
				// Undo doesn't fail: the clip gets its name back, and the file keeps the one it has.
				run(song.client, "history.undo");
				CHECK(byId(run(song.client, "pool.get").at("clips"), kick).at("name") == "kick");
				CHECK(song.pathOf(kick) == song.media / "Low.wav");
			});
	REQUIRE(finished.at("state") == "done");
	CHECK(finished.at("result").at("missing").empty());
	CHECK(filesIn(song.media) == 2);
}
