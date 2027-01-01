// SPDX-License-Identifier: GPL-3.0-or-later
// The media library (#196, docs/features/media-library.md): scanning folders for media files, the favorites, browsing
// the disk, text search, attribute filters and the attributes the user gives files.
#include "engine/audiofile/audiofile.h"
#include "engine/engine.h"
#include "engine/media/medialibrary.h"
#include "engine/midifile/smf.h"
#include "platform/audio/device.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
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

	void writeAudio(const fs::path& path, int64_t frames, int channels = 1)
	{
		fs::create_directories(path.parent_path());
		WriteOptions options;
		options.sampleRate = 48000.0;
		options.channels = channels;
		const auto writer = AudioFileWriter::create(path.u8string(), options);
		const std::vector<float> samples(static_cast<size_t>(frames) * static_cast<size_t>(channels), 0.25f);
		writer->write(samples.data(), static_cast<size_t>(frames));
		writer->close();
	}

	// Two quarter notes at 60 BPM, then two at 120: 3 seconds.
	midifile::File midiFile()
	{
		midifile::File file;
		file.tracks.resize(1);
		file.tracks[0].events = {midifile::metaEvent(0, midifile::g_metaTempo, {0x0F, 0x42, 0x40}),
			midifile::metaEvent(960, midifile::g_metaTempo, {0x07, 0xA1, 0x20})};
		file.tracks[0].end = 1920;
		return file;
	}

	void writeMidi(const fs::path& path)
	{
		fs::create_directories(path.parent_path());
		midifile::save(midiFile(), path.u8string());
	}

	// The same MIDI file in a RIFF container: "RIFF", its size, the form type RMID and a "data" chunk, which
	// midifile::read takes.
	void writeRmid(const fs::path& path)
	{
		fs::create_directories(path.parent_path());
		const std::vector<uint8_t> midi = midifile::write(midiFile());
		std::vector<uint8_t> bytes{'R', 'I', 'F', 'F', 0, 0, 0, 0, 'R', 'M', 'I', 'D', 'd', 'a', 't', 'a'};
		for (int i = 0; i < 4; ++i)
			bytes.push_back(static_cast<uint8_t>(midi.size() >> (8 * i)));
		bytes.insert(bytes.end(), midi.begin(), midi.end());
		std::ofstream out(path, std::ios::binary);
		out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	}

	void writeText(const fs::path& path)
	{
		fs::create_directories(path.parent_path());
		std::ofstream(path) << "no media";
	}

	// Makes a file size bytes long without writing them: a sparse file, where the file system supports it.
	bool makeSparse(const fs::path& file, uint64_t size)
	{
#ifdef _WIN32
		HANDLE handle = CreateFileW(
			file.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (handle == INVALID_HANDLE_VALUE)
			return false;
		DWORD bytes = 0;
		LARGE_INTEGER end{};
		end.QuadPart = static_cast<LONGLONG>(size);
		const bool done = DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &bytes, nullptr) != 0 &&
			SetFilePointerEx(handle, end, nullptr, FILE_BEGIN) != 0 && SetEndOfFile(handle) != 0;
		CloseHandle(handle);
		return done;
#else
		std::error_code error;
		fs::resize_file(file, size, error);
		return !error;
#endif
	}

	struct Library
	{
		test::TempDir dir;
		fs::path loops = dir.path() / "loops";
		fs::path settings = dir.path() / "settings";
		Engine engine{gnubase::audio::makeBackends(), settings};
		Client client{engine};

		Library()
		{
			writeAudio(loops / "Drums 01.wav", 48000);
			writeAudio(loops / "Snare-Rim.wav", 24000, 2);
			writeAudio(loops / "deep" / "Bass.wav", 4800);
			writeMidi(loops / "deep" / "Groove.mid");
			writeText(loops / "notes.txt");
			writeText(loops / "broken.wav");
			writeAudio(loops / "._Drums 01.wav", 10);
			writeAudio(loops / ".hidden" / "Secret.wav", 10);
		}

		std::string path(const fs::path& file) const { return (loops / file).u8string(); }

		Json scanned(const Json& started)
		{
			const Json job = test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			return job.at("result");
		}

		Json scan(const fs::path& folder)
		{
			return scanned(run(client, "mediaLibrary.scan", {{"folder", folder.u8string()}}));
		}

		std::vector<std::string> names(const Json& search = Json::object())
		{
			std::vector<std::string> found;
			const Json result = run(client, "mediaLibrary.search", search);
			for (const Json& file : result.at("files"))
				found.push_back(file.at("name").get<std::string>());
			return found;
		}

		void tag(const std::vector<std::string>& files, const Json& attributes)
		{
			run(client, "mediaLibrary.setAttributes", {{"files", files}, {"attributes", attributes}});
		}
	};

	using Names = std::vector<std::string>;

	// Waits until the condition holds, 30 seconds at most: tests wait for the state itself, never for a time.
	template <typename Condition> bool eventually(Condition condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (!condition())
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		return true;
	}
}

TEST_CASE("a text search combines words with and, or, not, parentheses and quotation marks", "[unit]")
{
	const auto fits = [](const std::string& search, const std::string& text)
	{ return TextSearch(search).matches(text); };
	CHECK(fits("", "anything"));
	CHECK(fits("DRUM", "drumloop"));
	CHECK(fits("drum loop", "loop of drums"));
	CHECK_FALSE(fits("drum loop", "drums"));
	CHECK(fits("drum and loop", "drumloop"));
	CHECK_FALSE(fits("drum + loop", "drum"));
	CHECK(fits("drum or bass", "bass"));
	CHECK(fits("drum, bass", "drum"));
	CHECK_FALSE(fits("drum, bass", "piano"));
	CHECK_FALSE(fits("not drum", "drum"));
	CHECK(fits("-drum", "bass"));
	CHECK(fits("loop -drum", "bass loop"));
	CHECK_FALSE(fits("snare-rim", "snare-rim")); // the hyphen is "not" (reference manual p. 783)
	CHECK(fits("\"snare-rim\"", "a snare-rim"));
	CHECK_FALSE(fits("\"loop of\"", "of loop"));
	// "and" binds before "or", unless parentheses say otherwise.
	CHECK(fits("a or b and c", "a"));
	CHECK_FALSE(fits("(a or b) + c", "a"));
	CHECK(fits("(a or b) + c", "bc"));
	CHECK_FALSE(fits("not (a or b)", "b"));
	CHECK(fits("not not a", "a"));
	// Half typed searches: what has nothing after it doesn't count.
	CHECK(fits("a or", "a"));
	CHECK(fits("a -", "a"));
	CHECK(fits("a and (", "a"));
	CHECK(fits("()", "x"));
	CHECK(fits("\"a", "a"));
	CHECK_FALSE(fits(") a", "b"));
}

TEST_CASE("media library tags name drums or effects by their words", "[unit]")
{
	struct Tag
	{
		const char* tag;
		bool expected;
	};
	const std::vector<Tag> tags = {
		{"Drum&Percussion", true},
		{"Drums", true},
		{"Drum Loops", true},
		{"Drumkit", true},
		{"Percussion", true},
		{"Percussion Loops", true},
		{"FX", true},
		{"FX Loops", true},
		{"FX & Ambience", true},
		{"SFX", true},
		{"Effects", true},
		{"Effect Loops", true},
		{"Drums & Bass", true},
		{"Chromatic Percussion", false},
		{"Chromatic Percussion Loops", false},
		{"Bass", false},
		{"Synth", false},
		{"", false},
	};
	for (const Tag& each : tags)
	{
		INFO(each.tag);
		CHECK(drumsOrEffectsTag(each.tag) == each.expected);
	}
}

TEST_CASE("scanning a folder puts its media files into the library and keeps them", "[integration]")
{
	Library library;
	CHECK(library.scan(library.loops) == Json{{"added", 4}, {"changed", 0}, {"removed", 0}, {"unreadable", 1}});
	CHECK(library.names() == Names{"Bass.wav", "Drums 01.wav", "Groove.mid", "Snare-Rim.wav"});
	const Json files = run(library.client, "mediaLibrary.search").at("files");
	CHECK(files.at(3).at("path") == library.path("Snare-Rim.wav"));
	CHECK(files.at(3).at("type") == "audio");
	CHECK(files.at(3).at("length") == 0.5);
	CHECK(files.at(3).at("channels") == 2);
	CHECK(files.at(3).at("sampleRate") == 48000.0);
	CHECK(files.at(2).at("type") == "midi");
	CHECK(files.at(2).at("length") == 3.0);
	CHECK(files.at(2).at("attributes") == Json{{"tempo", 60.0}});

	// Nothing changed; then a file is new, one changed and one is gone. Attributes stay.
	library.tag({library.path("Drums 01.wav"), library.path("Snare-Rim.wav")}, {{"category", "Drums"}});
	CHECK(library.scan(library.loops) == Json{{"added", 0}, {"changed", 0}, {"removed", 0}, {"unreadable", 1}});
	writeAudio(library.loops / "New.wav", 100);
	writeAudio(library.loops / "Snare-Rim.wav", 96000);
	fs::remove(library.loops / "deep" / "Bass.wav");
	CHECK(library.scanned(run(library.client, "mediaLibrary.scan")) ==
		Json{{"added", 1}, {"changed", 1}, {"removed", 1}, {"unreadable", 1}});
	CHECK(library.names() == Names{"Drums 01.wav", "Groove.mid", "New.wav", "Snare-Rim.wav"});
	const Json snare = run(library.client, "mediaLibrary.search", {{"text", "rim"}}).at("files").at(0);
	CHECK(snare.at("length") == 2.0);
	CHECK(snare.at("attributes") == Json{{"category", "Drums"}});

	// Another engine with the same settings folder reads the library.
	Engine other(gnubase::audio::makeBackends(), library.settings);
	Client client(other);
	CHECK(run(client, "mediaLibrary.get").at("folders") == Json::array({library.loops.u8string()}));
	CHECK(run(client, "mediaLibrary.search", {{"text", "category"}}).at("total") == 0);
	CHECK(run(client, "mediaLibrary.search", {{"text", "drums"}}).at("total") == 2);
}

TEST_CASE("a scan waits while the transport plays or records, and reads the folders once it stops", "[integration]")
{
	Library library;
	REQUIRE(library.scan(library.loops).at("added") == 4);
	const auto job = [&library](const Json& started)
	{ return run(library.client, "job.get", {{"job", started.at("job").at("id").get<uint64_t>()}}).at("job"); };
	const auto shown = [&library](const std::string& name)
	{
		const Names names = library.names();
		return std::find(names.begin(), names.end(), name) != names.end();
	};

	// Nothing plays: the scan goes on at once and says that it doesn't wait.
	const Json started = run(library.client, "mediaLibrary.scan");
	CHECK(started.at("job").at("waiting") == false);
	REQUIRE(library.scanned(started).at("added") == 0);

	// While the transport plays, a scan waits for it (reference manual p. 807): it reads nothing until it stops.
	writeAudio(library.loops / "New.wav", 100);
	run(library.client, "transport.play");
	REQUIRE(run(library.client, "transport.get").at("playing") == true);
	const Json waiting = run(library.client, "mediaLibrary.scan");
	REQUIRE(eventually([&] { return job(waiting).at("waiting") == true; }));
	CHECK_THAT(job(waiting).at("detail").get<std::string>(), ContainsSubstring("playback"));
	CHECK(job(waiting).at("state") == "running");
	CHECK(!shown("New.wav"));
	run(library.client, "transport.stop");
	const Json done = test::waitForJob(library.client, waiting.at("job").at("id").get<uint64_t>());
	REQUIRE(done.at("state") == "done");
	CHECK(done.at("waiting") == false);
	CHECK(done.at("result").at("added") == 1);
	CHECK(shown("New.wav"));

	// A recording holds it back too.
	writeAudio(library.loops / "Take.wav", 100);
	run(library.client, "transport.record", {{"record", true}});
	REQUIRE(run(library.client, "transport.get").at("recording") == true);
	const Json recorded = run(library.client, "mediaLibrary.scan");
	REQUIRE(eventually([&] { return job(recorded).at("waiting") == true; }));
	CHECK(!shown("Take.wav"));
	run(library.client, "transport.stop");
	CHECK(test::waitForJob(library.client, recorded.at("job").at("id").get<uint64_t>()).at("state") == "done");
	CHECK(shown("Take.wav"));
}

TEST_CASE("a scan that reads the folders waits before the next file while the transport plays", "[integration]")
{
	Library library;
	REQUIRE(library.scan(library.loops).at("added") == 4);
	writeAudio(library.loops / "Late.wav", 100);
	// The scan is held at the first file that it reads, so that the transport starts while it is reading the folders.
	test::HeldJob held(library.engine, "mediaLibrary.scan");
	const Json started = run(library.client, "mediaLibrary.scan");
	REQUIRE(held.waitUntilHeld());
	run(library.client, "transport.play");
	REQUIRE(run(library.client, "transport.get").at("playing") == true);
	held.release();

	// It asks before each file (reference manual p. 807), so it waits for the transport rather than going on reading,
	// and the job says so.
	const auto job = [&library, &started]
	{ return run(library.client, "job.get", {{"job", started.at("job").at("id").get<uint64_t>()}}).at("job"); };
	REQUIRE(eventually([&] { return job().at("waiting") == true; }));
	CHECK_THAT(job().at("detail").get<std::string>(), ContainsSubstring("playback"));
	CHECK(job().at("state") == "running");

	// Once the transport stops, it reads what is left and ends.
	run(library.client, "transport.stop");
	const Json done = test::waitForJob(library.client, started.at("job").at("id").get<uint64_t>());
	REQUIRE(done.at("state") == "done");
	CHECK(done.at("waiting") == false);
	CHECK(done.at("result").at("added") == 1);
}

TEST_CASE("a scan looks at the first bytes of a file that names no media type before it reads it", "[integration]")
{
	Library library;
	REQUIRE(library.scan(library.loops).at("added") == 4);
	// A SoundFont of 64 GiB, which is a RIFF container whose form type isn't RMID: more memory than a test machine
	// has, so a scan that read it through would fail with std::bad_alloc or take minutes.
	const fs::path image = library.loops / "Image.dat";
	{
		// "RIFF", the size of the rest of the file, which 64 GiB leaves at zero in four bytes, and the form type.
		std::ofstream(image, std::ios::binary) << std::string("RIFF") + std::string(4, '\0') + "sfbk";
	}
	if (!makeSparse(image, uint64_t{64} << 30))
		SKIP("this file system can't make sparse files");
	// A small MIDI file in a RIFF container whose name says nothing of it: the scan keeps it as MIDI.
	writeRmid(library.loops / "Song.rmi");
	const auto before = std::chrono::steady_clock::now();
	const Json result = library.scanned(run(library.client, "mediaLibrary.scan", {{"unknownTypes", true}}));
	// A runner that reads the whole file through needs minutes, even on a busy machine.
	CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(30));
	CHECK(result.at("added") == 1);
	CHECK(run(library.client, "mediaLibrary.search", {{"text", "image.dat"}}).at("total") == 0);
	const Json song = run(library.client, "mediaLibrary.search", {{"text", "song.rmi"}}).at("files").at(0);
	CHECK(song.at("type") == "midi");
	CHECK(song.at("length") == 3.0);
}

TEST_CASE("a scan reads the files whose extension names no media type only when it is asked to", "[integration]")
{
	Library library;
	// A Wave file named .dat and a MIDI file named .song, beside a text file that no scan can read as media.
	fs::copy_file(library.loops / "Drums 01.wav", library.loops / "Loop.dat");
	fs::copy_file(library.loops / "deep" / "Groove.mid", library.loops / "Song.song");
	REQUIRE(library.scan(library.loops).at("added") == 4);
	CHECK(run(library.client, "mediaLibrary.search", {{"text", "loop.dat"}}).at("total") == 0);

	// Scan Unknown File Types (p. 807) tries every file and keeps those that it can read, as audio or as MIDI.
	const Json result = library.scanned(run(library.client, "mediaLibrary.scan", {{"unknownTypes", true}}));
	CHECK(result.at("added") == 2);
	CHECK(result.at("unreadable") == 1); // the file named as audio that isn't, not the text file
	const Json found = run(library.client, "mediaLibrary.search", {{"types", {"audio", "midi"}}}).at("files");
	const auto file = [&found](const std::string& name) -> Json
	{
		for (const Json& each : found)
			if (each.at("name") == name)
				return each;
		return {};
	};
	REQUIRE(file("Loop.dat").at("type") == "audio");
	CHECK(file("Loop.dat").at("length") == 1.0);
	CHECK(file("Loop.dat").at("sampleRate") == 48000.0);
	REQUIRE(file("Song.song").at("type") == "midi");
	CHECK(file("Song.song").at("length") == 3.0);
	CHECK(file("Song.song").at("attributes") == Json{{"tempo", 60.0}});
	CHECK(run(library.client, "mediaLibrary.search", {{"text", "notes"}}).at("total") == 0);

	// The files stay in the library, as the files of a known type do.
	CHECK(library.scanned(run(library.client, "mediaLibrary.scan")).at("added") == 0);
	CHECK(file("Loop.dat") == run(library.client, "mediaLibrary.search", {{"text", "loop.dat"}}).at("files").at(0));
}

#ifdef _WIN32
TEST_CASE("a folder spelled in another case brings no file into the library twice", "[integration]")
{
	Library library;
	const fs::path other = library.dir.path() / "LOOPS";
	const auto scan = [&library](const Json& given) { return library.scanned(given).at("added"); };
	CHECK(library.scan(library.loops / "deep").at("added") == 2);
	library.tag({library.path(fs::path("deep") / "Bass.wav")}, {{"category", "Bass"}});
	// It takes the place of the one inside it.
	CHECK(library.scan(other).at("added") == 2);
	CHECK(library.scan(library.loops).at("added") == 0);
	CHECK(scan(run(library.client, "mediaLibrary.addFavorite", {{"folder", library.loops.u8string()}})) == 0);
	CHECK(library.scan(library.loops / "DEEP").at("added") == 0);
	CHECK(library.names({{"filters", {{{"attribute", "category"}, {"values", {"Bass"}}}}}}) == Names{"Bass.wav"});
	CHECK(run(library.client, "mediaLibrary.get").at("files") == 4);

	const Json browsed = run(library.client, "mediaLibrary.browse", {{"folder", (other / "Deep").u8string()}});
	CHECK(browsed.at("files").at(0).at("attributes") == Json{{"category", "Bass"}});
	library.tag({(other / "DEEP" / "bass.wav").u8string()}, {{"category", nullptr}});
	CHECK(library.names({{"text", "bass"}}) == Names{"Bass.wav"});
	CHECK(library.names({{"filters", {{{"attribute", "category"}, {"values", {"Bass"}}}}}}).empty());
}
#endif

#if defined(_WIN32) || defined(__linux__) // macOS takes no such names
TEST_CASE("a file or folder whose name isn't valid text is left out of a scan and of browsing", "[integration]")
{
	Library library;
#ifdef _WIN32
	const fs::path file(L"Caf\xD800.wav"); // half a surrogate pair
	const fs::path folder(L"Caf\xD800");
#else
	const fs::path file("Caf\xE9.wav"); // Latin-1
	const fs::path folder("Caf\xE9");
#endif
	fs::copy_file(library.loops / "Drums 01.wav", library.loops / file);
	fs::create_directory(library.loops / folder);
	fs::copy_file(library.loops / "Drums 01.wav", library.loops / folder / "Inside.wav");
	CHECK(library.scan(library.loops) == Json{{"added", 4}, {"changed", 0}, {"removed", 0}, {"unreadable", 3}});
	CHECK(library.names() == Names{"Bass.wav", "Drums 01.wav", "Groove.mid", "Snare-Rim.wav"});
	const Json browsed = run(library.client, "mediaLibrary.browse", {{"folder", library.loops.u8string()}});
	CHECK(browsed.at("folders").size() == 1);
	CHECK(browsed.at("total") == 3);
}
#endif

TEST_CASE("the files of a folder that isn't there now stay in the library", "[integration]")
{
	Library library;
	library.scan(library.loops);
	const fs::path away = library.dir.path() / "away";
	fs::rename(library.loops, away);
	CHECK(library.scanned(run(library.client, "mediaLibrary.scan")).at("removed") == 0);
	CHECK(library.names().size() == 4);
	CHECK_THAT(library.client.call("mediaLibrary.scan", {{"folder", library.loops.u8string()}}).error,
		ContainsSubstring("there is no folder"));
	fs::rename(away, library.loops);
}

TEST_CASE("scanned folders: one inside another, taking one out, and a cancelled scan", "[integration]")
{
	Library library;
	const Json folders = Json::array({library.loops.u8string()});
	library.scan(library.loops / "deep");
	library.scan(library.loops);
	CHECK(run(library.client, "mediaLibrary.get").at("folders") == folders);
	library.scan(library.loops / "deep");
	CHECK(run(library.client, "mediaLibrary.get").at("folders") == folders);
	CHECK(run(library.client, "mediaLibrary.get").at("files") == 4);

	CHECK_THAT(library.client.call("mediaLibrary.removeFolder", {{"folder", library.path("deep")}}).error,
		ContainsSubstring("isn't one of the library's folders"));
	run(library.client, "mediaLibrary.removeFolder", {{"folder", library.loops.u8string()}});
	CHECK(run(library.client, "mediaLibrary.get").at("files") == 0);
	CHECK(fs::exists(library.loops / "Drums 01.wav"));

	// A folder taken out while its scan runs brings no files.
	{
		test::HeldJob held(library.engine, "mediaLibrary.scan");
		const Json started = run(library.client, "mediaLibrary.scan", {{"folder", library.loops.u8string()}});
		REQUIRE(held.waitUntilHeld());
		CHECK(run(library.client, "mediaLibrary.scan", {{"folder", library.loops.u8string()}}).at("job").at("id") ==
			started.at("job").at("id"));
		run(library.client, "mediaLibrary.removeFolder", {{"folder", library.loops.u8string()}});
		CHECK(held.release());
		CHECK(library.scanned(started).at("added") == 0);
	}
	{
		test::HeldJob held(library.engine, "mediaLibrary.scan");
		const Json started = run(library.client, "mediaLibrary.scan", {{"folder", library.loops.u8string()}});
		REQUIRE(held.waitUntilHeld());
		run(library.client, "job.cancel", {{"job", started.at("job").at("id")}});
		CHECK(held.release());
		CHECK(test::waitForJob(library.client, started.at("job").at("id").get<uint64_t>()).at("state") == "cancelled");
	}
	CHECK(library.names().empty());

	CHECK_THAT(library.client.call("mediaLibrary.scan", {{"folder", "loops"}}).error,
		ContainsSubstring("must be an absolute path"));
	CHECK_THAT(
		library.client.call("mediaLibrary.finishScan", {{"files", Json::object()}, {"removed", Json::array()}}).error,
		ContainsSubstring("only a scan"));
}

TEST_CASE("searching the library by text, folder, type and attributes", "[integration]")
{
	Library library;
	library.scan(library.loops);
	const std::string drums = library.path("Drums 01.wav");
	const std::string snare = library.path("Snare-Rim.wav");
	const std::string bass = library.path(fs::path("deep") / "Bass.wav");
	library.tag({drums, snare}, {{"category", "Drum&Percussion"}, {"rating", 4}});
	library.tag({drums}, {{"style", "Funk"}, {"tempo", 120}});
	library.tag({bass}, {{"category", "Bass"}, {"style", "Funk"}, {"rating", 5}});

	CHECK(library.names({{"text", "drum"}}) == Names{"Drums 01.wav", "Snare-Rim.wav"}); // the name or an attribute
	CHECK(library.names({{"text", "funk -drum"}}) == Names{"Bass.wav"});
	CHECK(library.names({{"text", "120"}}) == Names{"Drums 01.wav"});
	CHECK(library.names({{"folder", library.path("deep")}}) == Names{"Bass.wav", "Groove.mid"});
	CHECK(library.names({{"types", {"midi"}}}) == Names{"Groove.mid"});

	const Json filtered = run(library.client, "mediaLibrary.search",
		{{"filters", {{{"attribute", "category"}, {"values", {"Bass"}}}}}, {"count", {"category", "style", "rating"}}});
	REQUIRE(filtered.at("total") == 1);
	CHECK(filtered.at("files").at(0).at("name") == "Bass.wav");
	// The filtered attribute still counts all its values, the others only what is left.
	CHECK(filtered.at("counts").at("category") ==
		Json{{{"value", "Bass"}, {"count", 1}}, {{"value", "Drum&Percussion"}, {"count", 2}}});
	CHECK(filtered.at("counts").at("rating") == Json::array({{{"value", 5}, {"count", 1}}}));
	CHECK(library.names({{"filters",
			  {{{"attribute", "category"}, {"values", {"Bass", "Drum&Percussion"}}},
				  {{"attribute", "style"}, {"values", {"Funk"}}}}}}) == Names{"Bass.wav", "Drums 01.wav"});

	const Json limited = run(library.client, "mediaLibrary.search", {{"limit", 1}});
	CHECK(limited.at("files").size() == 1);
	CHECK(limited.at("total") == 4);

	// Attributes go with null or an empty text; the others stay. The MIDI file's own tempo comes back.
	const std::string groove = library.path(fs::path("deep") / "Groove.mid");
	library.tag({groove}, {{"tempo", 90}});
	library.tag({groove, drums}, {{"tempo", nullptr}, {"style", ""}});
	const Json files = run(library.client, "mediaLibrary.search").at("files");
	CHECK(files.at(1).at("attributes") == Json{{"category", "Drum&Percussion"}, {"rating", 4}});
	CHECK(files.at(2).at("attributes") == Json{{"tempo", 60.0}});
	CHECK_THAT(
		library.client
			.call("mediaLibrary.setAttributes", {{"files", {drums, "nowhere.wav"}}, {"attributes", {{"rating", 1}}}})
			.error,
		ContainsSubstring("isn't in the media library"));
	CHECK(run(library.client, "mediaLibrary.search").at("files") == files); // all or none
	CHECK_FALSE(
		library.client.call("mediaLibrary.setAttributes", {{"files", {drums}}, {"attributes", {{"rating", 6}}}}).ok());
}

TEST_CASE("the rating filter leaves the files rated at least as many stars", "[integration]")
{
	Library library;
	library.scan(library.loops);
	const std::string drums = library.path("Drums 01.wav");
	const std::string snare = library.path("Snare-Rim.wav");
	const std::string bass = library.path(fs::path("deep") / "Bass.wav");
	library.tag({drums, snare}, {{"rating", 4}});
	library.tag({bass}, {{"rating", 2}});

	// Bass.wav, Drums 01.wav, Groove.mid and Snare-Rim.wav; the MIDI file has no rating.
	CHECK(library.names() == Names{"Bass.wav", "Drums 01.wav", "Groove.mid", "Snare-Rim.wav"});
	CHECK(library.names({{"rating", 1}}) == Names{"Bass.wav", "Drums 01.wav", "Snare-Rim.wav"});
	CHECK(library.names({{"rating", 3}}) == Names{"Drums 01.wav", "Snare-Rim.wav"});
	CHECK(library.names({{"rating", 5}}).empty());
	// The other filters and the counts leave what it leaves, as the attribute filters do.
	const Json found = run(library.client, "mediaLibrary.search", {{"rating", 2}, {"count", {"rating"}}});
	CHECK(found.at("total") == 3);
	CHECK(found.at("counts").at("rating") == Json::array({{{"value", 2}, {"count", 1}}, {{"value", 4}, {"count", 2}}}));
	CHECK(library.names({{"rating", 2}, {"text", "drum"}}) == Names{"Drums 01.wav"});
	CHECK(!library.client.call("mediaLibrary.search", {{"rating", 0}}).ok());
}

TEST_CASE("the logical filter compares attributes with its operators, and a file must fit every line", "[integration]")
{
	Library library;
	library.scan(library.loops);
	const std::string drums = library.path("Drums 01.wav");
	const std::string snare = library.path("Snare-Rim.wav");
	const std::string bass = library.path(fs::path("deep") / "Bass.wav");
	library.tag({drums, snare}, {{"category", "Drum&Percussion"}, {"rating", 4}});
	library.tag({drums}, {{"style", "Funky Break"}, {"tempo", 120}, {"comment", "warm"}});
	library.tag({bass}, {{"category", "Bass"}, {"rating", 5}, {"key", "C"}});

	// The files that fit the conditions, which a search takes as its logical filter (reference manual pp. 791-793).
	const auto fits = [&library](const Json& conditions) { return library.names({{"logical", conditions}}); };
	// A condition on one attribute, or on every one of them without a name.
	const auto one = [](const char* attribute, const char* op, const Json& value)
	{
		Json condition = {{"operator", op}, {"value", value}};
		if (attribute != nullptr)
			condition["attributes"] = Json::array({attribute});
		return Json::array({condition});
	};

	// contains, in any case; matches words wants whole words; omits is the other way round.
	CHECK(fits(one("category", "contains", "drum")) == Names{"Drums 01.wav", "Snare-Rim.wav"});
	CHECK(fits(one("style", "matchesWords", "funky break")) == Names{"Drums 01.wav"});
	CHECK(fits(one("style", "matchesWords", "funk")) == Names{});
	CHECK(fits(one("category", "omits", "drum")) == Names{"Bass.wav", "Groove.mid"});
	// equals wants the whole value, with the file's extension for its name; numbers equal too.
	CHECK(fits(one("name", "equals", "Bass.wav")) == Names{"Bass.wav"});
	CHECK(fits(one("name", "equals", "Bass")) == Names{});
	CHECK(fits(one("rating", "equals", 4)) == Names{"Drums 01.wav", "Snare-Rim.wav"});
	// atLeast, atMost and inRange compare numbers, and a text that is one counts.
	CHECK(fits(one("rating", "atLeast", 5)) == Names{"Bass.wav"});
	CHECK(fits(one("rating", "atMost", "4")) == Names{"Drums 01.wav", "Snare-Rim.wav"});
	CHECK(fits(Json::array({{{"attributes", {"tempo"}}, {"operator", "inRange"}, {"value", 100}, {"to", 130}}})) ==
		Names{"Drums 01.wav"});
	// is empty finds the files that have no value of the attribute.
	CHECK(fits(one("key", "isEmpty", nullptr)) == Names{"Drums 01.wav", "Groove.mid", "Snare-Rim.wav"});
	// matches takes boolean operators and quotation marks, as the text search does; Any Attribute looks at the
	// name and the attributes, as the text search does too.
	CHECK(fits(one("comment", "matches", "warm or cold")) == Names{"Drums 01.wav"});
	CHECK(fits(Json::array({{{"operator", "matches"}, {"value", "groove"}}})) == Names{"Groove.mid"});
	CHECK(fits(Json::array({{{"operator", "contains"}, {"value", "rim"}}})) == Names{"Snare-Rim.wav"});
	// Several attributes match either one of them.
	CHECK(fits(Json::array({{{"attributes", {"category", "key"}}, {"operator", "equals"}, {"value", "C"}}})) ==
		Names{"Bass.wav"});

	// The words of another script's letters count as words too, so a line of them finds the file that has them
	// rather than every file; a value without a word, such as "-", counts as one with nothing typed in it.
	library.tag({bass},
		{{"comment",
			"\xC3\x9C"
			"ber Fl\xC3\xB6te"}});                                              // Über Flöte
	library.tag({snare}, {{"author", "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"}}); // 日本語
	CHECK(fits(one("comment", "matchesWords", "fl\xC3\xB6te")) == Names{"Bass.wav"});
	CHECK(fits(one("author", "matchesWords", "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E")) == Names{"Snare-Rim.wav"});
	CHECK(fits(one("comment", "matchesWords", "fl")) == Names{}); // a word is whole
	CHECK(fits(one("name", "matchesWords", "-")) == Names{"Bass.wav", "Drums 01.wav", "Groove.mid", "Snare-Rim.wav"});

	// Any Attribute looks at the name and the attributes, as the text search does: the numbers of the row, which
	// the user never sees, count only when a line names the attribute they belong to.
	const Json all = run(library.client, "mediaLibrary.search").at("files");
	const auto file = [&all](const char* name)
	{
		for (const Json& each : all)
			if (each.at("name") == name)
				return each;
		return Json();
	};
	const Json drumsFile = file("Drums 01.wav");
	const Json bassFile = file("Bass.wav");
	REQUIRE(drumsFile.contains("size"));
	REQUIRE(bassFile.contains("length"));
	const std::string size = std::to_string(drumsFile.at("size").get<int64_t>());
	const std::string length = bassFile.at("length").dump();
	CHECK(fits(Json::array({{{"operator", "contains"}, {"value", size}}})) == Names{});
	CHECK(fits(Json::array({{{"operator", "contains"}, {"value", length}}})) == Names{});
	CHECK(fits(Json::array({{{"operator", "omits"}, {"value", size}}})) ==
		Names{"Bass.wav", "Drums 01.wav", "Groove.mid", "Snare-Rim.wav"});
	// Naming them, the four numbers are there: the size that two files share, and a length with its decimals.
	CHECK(fits(one("size", "contains", size)) == Names{"Drums 01.wav", "Snare-Rim.wav"});
	CHECK(fits(one("length", "equals", bassFile.at("length"))) == Names{"Bass.wav"});

	// Every line must fit, and one that has nothing typed in it yet doesn't count, as while the user types.
	CHECK(fits(Json::array({{{"attributes", {"rating"}}, {"operator", "atLeast"}, {"value", 4}},
			  {{"attributes", {"category"}}, {"operator", "contains"}, {"value", "bass"}}})) == Names{"Bass.wav"});
	CHECK(fits(Json::array({{{"operator", "contains"}, {"value", ""}}})) ==
		Names{"Bass.wav", "Drums 01.wav", "Groove.mid", "Snare-Rim.wav"});
	// The text search and the attribute filter go with it, and the counts show what it leaves.
	CHECK(library.names({{"text", "drum"},
			  {"logical", Json::array({{{"attributes", {"rating"}}, {"operator", "atMost"}, {"value", 4}}})}}) ==
		Names{"Drums 01.wav", "Snare-Rim.wav"});
	CHECK(
		library.names({{"filters", {{{"attribute", "rating"}, {"values", {4}}}}},
			{"logical", Json::array({{{"attributes", {"category"}}, {"operator", "contains"}, {"value", "drum"}}})}}) ==
		Names{"Drums 01.wav", "Snare-Rim.wav"});
	CHECK(run(library.client, "mediaLibrary.search",
			  {{"logical", Json::array({{{"attributes", {"category"}}, {"operator", "contains"}, {"value", "drum"}}})},
				  {"count", {"category", "rating"}}})
			  .at("counts")
			  .at("category") == Json::array({{{"value", "Drum&Percussion"}, {"count", 2}}}));

	// What doesn't fit is a mistake of the client, not an empty result.
	const auto fails = [&library](const Json& conditions)
	{ return library.client.call("mediaLibrary.search", {{"logical", conditions}}).error; };
	CHECK_THAT(fails(Json::array({{{"operator", "contains"}, {"value", "x"}},
				   {{"attributes", {"nowhere"}}, {"operator", "contains"}, {"value", "x"}}})),
		ContainsSubstring("there is no attribute nowhere"));
	// The schema of the command takes an operator of the filter's and at most seven lines.
	CHECK(fails(Json::array({{{"attributes", {"name"}}, {"operator", "like"}, {"value", "x"}}})).find("operator") !=
		std::string::npos);
	CHECK_THAT(fails(Json::array({{{"attributes", {"rating"}}, {"operator", "inRange"}, {"value", 1}}})),
		ContainsSubstring("takes a value and a to"));
	Json eight = Json::array();
	for (int i = 0; i < 8; ++i)
		eight.push_back({{"attributes", {"name"}}, {"operator", "contains"}, {"value", "x"}});
	CHECK(fails(eight).find("logical") != std::string::npos);
	// A line with nothing typed in it yet doesn't count, as while the user types.
	CHECK(fits(Json::array({{{"attributes", {"name"}}, {"operator", "atLeast"}}})) ==
		Names{"Bass.wav", "Drums 01.wav", "Groove.mid", "Snare-Rim.wav"});
}

TEST_CASE("the user's own attributes: defining them, giving files values and searching for them", "[integration]")
{
	Library library;
	library.scan(library.loops);
	const std::string drums = library.path("Drums 01.wav");
	const std::string bass = library.path(fs::path("deep") / "Bass.wav");
	CHECK(run(library.client, "mediaLibrary.addUserAttribute", {{"name", "Mood"}, {"type", "text"}}) ==
		Json{{"attribute", {{"name", "Mood"}, {"type", "text"}}}});
	run(library.client, "mediaLibrary.addUserAttribute", {{"name", "BPM drift"}, {"type", "number"}});
	run(library.client, "mediaLibrary.addUserAttribute", {{"name", "Loop"}, {"type", "boolean"}});

	// The attributes a search can use (reference manual pp. 793-800): the library's own, by their group, and the
	// user's.
	const auto attribute = [&library](const std::string& name)
	{
		const Json attributes = run(library.client, "mediaLibrary.get").at("attributes");
		for (const Json& each : attributes)
			if (each.at("name") == name)
				return each;
		return Json();
	};
	CHECK(attribute("name") == Json{{"name", "name"}, {"type", "text"}, {"group", "media"}});
	CHECK(attribute("rating") == Json{{"name", "rating"}, {"type", "number"}, {"group", "musical"}});
	CHECK(attribute("author") == Json{{"name", "author"}, {"type", "text"}, {"group", "file"}});
	CHECK(attribute("Mood") == Json{{"name", "Mood"}, {"type", "text"}, {"group", "user"}});
	CHECK(attribute("Loop") == Json{{"name", "Loop"}, {"type", "boolean"}, {"group", "user"}});

	// A name that is empty, that the library has already, or that is too long is refused.
	CHECK_THAT(
		library.client.call("mediaLibrary.addUserAttribute", {{"name", " "}}).error, ContainsSubstring("needs a name"));
	CHECK_THAT(library.client.call("mediaLibrary.addUserAttribute", {{"name", "category"}}).error,
		ContainsSubstring("has an attribute called category"));
	CHECK_THAT(library.client.call("mediaLibrary.addUserAttribute", {{"name", "Mood"}}).error,
		ContainsSubstring("has an attribute called Mood"));
	CHECK_FALSE(
		library.client.call("mediaLibrary.addUserAttribute", {{"name", std::string(101, 'x')}, {"type", "text"}}).ok());
	// A name is one line of any text: a colon or a comma belongs to it, and its length counts characters rather
	// than bytes, so sixty Cyrillic letters are sixty of them.
	const std::string named = "BPM: source, take";
	CHECK(run(library.client, "mediaLibrary.addUserAttribute", {{"name", named}, {"type", "text"}}) ==
		Json{{"attribute", {{"name", named}, {"type", "text"}}}});
	std::string cyrillic;
	for (int i = 0; i < 60; ++i)
		cyrillic += "\xD0\x90";
	CHECK(
		run(library.client, "mediaLibrary.addUserAttribute", {{"name", cyrillic}, {"type", "text"}}).at("attribute") ==
		Json{{"name", cyrillic}, {"type", "text"}});
	CHECK_THAT(library.client.call("mediaLibrary.addUserAttribute", {{"name", "two\nlines"}}).error,
		ContainsSubstring("is one line"));

	// The values go by the type of the attribute, and null or an empty text takes one away.
	run(library.client, "mediaLibrary.setAttributes",
		{{"files", {drums, bass}}, {"user", {{"Mood", "calm"}, {"Loop", true}}}});
	run(library.client, "mediaLibrary.setAttributes", {{"files", {drums}}, {"user", {{"BPM drift", 2.5}}}});
	run(library.client, "mediaLibrary.setAttributes", {{"files", {drums}}, {"user", {{named, "slow"}}}});
	const auto attributesOf = [&library](const std::string& name)
	{
		const Json files = run(library.client, "mediaLibrary.search").at("files");
		for (const Json& file : files)
			if (file.at("name") == name)
				return file.at("attributes");
		return Json();
	};
	CHECK(attributesOf("Drums 01.wav") == Json{{"Mood", "calm"}, {"BPM drift", 2.5}, {"Loop", true}, {named, "slow"}});
	CHECK(attributesOf("Bass.wav") == Json{{"Mood", "calm"}, {"Loop", true}});
	CHECK_THAT(library.client.call("mediaLibrary.setAttributes", {{"files", {drums}}, {"user", {{"Mood", 3}}}}).error,
		ContainsSubstring("Mood is a text attribute"));
	CHECK_THAT(
		library.client.call("mediaLibrary.setAttributes", {{"files", {drums}}, {"user", {{"BPM drift", true}}}}).error,
		ContainsSubstring("BPM drift is a number attribute"));
	CHECK_THAT(
		library.client.call("mediaLibrary.setAttributes", {{"files", {drums}}, {"user", {{"Nowhere", "x"}}}}).error,
		ContainsSubstring("there is no user attribute Nowhere"));
	CHECK_THAT(library.client.call("mediaLibrary.setAttributes", {{"files", {drums}}}).error,
		ContainsSubstring("takes attributes or user"));

	// The text search, the attribute filter, the counts and the logical filter find them, also under a name with a
	// colon and a comma.
	CHECK(library.names({{"text", "calm"}}) == Names{"Bass.wav", "Drums 01.wav"});
	CHECK(library.names({{"text", "slow"}}) == Names{"Drums 01.wav"});
	CHECK(library.names({{"text", "calm true"}}) == Names{"Bass.wav", "Drums 01.wav"});
	CHECK(library.names({{"filters", {{{"attribute", "Mood"}, {"values", {"calm"}}}}}}) ==
		Names{"Bass.wav", "Drums 01.wav"});
	CHECK(run(library.client, "mediaLibrary.search", {{"count", {"Mood"}}}).at("counts").at("Mood") ==
		Json::array({{{"value", "calm"}, {"count", 2}}}));
	CHECK(library.names(
			  {{"logical", Json::array({{{"attributes", {"BPM drift"}}, {"operator", "atLeast"}, {"value", 1}}})}}) ==
		Names{"Drums 01.wav"});
	CHECK(library.names(
			  {{"logical", Json::array({{{"attributes", {"Loop"}}, {"operator", "equals"}, {"value", "true"}}})}}) ==
		Names{"Bass.wav", "Drums 01.wav"});
	CHECK(library.names(
			  {{"logical", Json::array({{{"attributes", {named}}, {"operator", "contains"}, {"value", "slow"}}})}}) ==
		Names{"Drums 01.wav"});

	// Another engine with the same settings folder has the definitions and the values.
	Engine other(gnubase::audio::makeBackends(), library.settings);
	Client client(other);
	CHECK(run(client, "mediaLibrary.search", {{"text", "calm"}}).at("total") == 2);
	CHECK(run(client, "mediaLibrary.get").at("attributes").size() == 21);

	// Taking the attribute away takes its values with it.
	run(library.client, "mediaLibrary.removeUserAttribute", {{"name", "Mood"}});
	CHECK(library.names({{"text", "calm"}}) == Names{});
	CHECK(attribute("Mood").is_null());
	CHECK(attribute("Loop") == Json{{"name", "Loop"}, {"type", "boolean"}, {"group", "user"}});
	CHECK_THAT(library.client.call("mediaLibrary.removeUserAttribute", {{"name", "Mood"}}).error,
		ContainsSubstring("there is no user attribute Mood"));
}

TEST_CASE("favorites are scanned folders with a name, and browsing shows the disk", "[integration]")
{
	Library library;
	const std::string loops = library.loops.u8string();
	Json browsed = run(library.client, "mediaLibrary.browse", {{"folder", loops}});
	CHECK(browsed.at("folder") == loops);
	CHECK(browsed.at("parent") == library.dir.path().lexically_normal().u8string());
	CHECK(browsed.at("folders") ==
		Json::array({{{"name", "deep"}, {"path", library.path("deep")}, {"scanned", false}, {"within", false},
			{"containsScanned", false}}}));
	REQUIRE(browsed.at("files").size() == 3); // broken.wav too: browsing doesn't open the files
	CHECK(browsed.at("files").at(1).at("name") == "Drums 01.wav");
	CHECK(browsed.at("files").at(1).at("inLibrary") == false);

	const Json added = run(library.client, "mediaLibrary.addFavorite", {{"folder", loops}});
	CHECK(added.at("favorite") == Json{{"name", "loops"}, {"folder", loops}});
	library.scanned(added);
	browsed = run(library.client, "mediaLibrary.browse", {{"folder", loops}});
	CHECK(browsed.at("scanned") == true);
	CHECK(browsed.at("within") == false);
	CHECK(browsed.at("folders").at(0).at("scanned") == true);
	CHECK(browsed.at("folders").at(0).at("within") == true);
	CHECK(browsed.at("files").at(1).at("inLibrary") == true);
	CHECK(browsed.at("files").at(1).at("length") == 1.0);
	CHECK(run(library.client, "mediaLibrary.browse", {{"folder", library.path("deep")}}).at("within") == true);

	// A folder that a scanned one is in says so, since it is the way to a scanned folder that is no favorite (p. 807).
	fs::create_directories(library.dir.path() / "elsewhere");
	const Json around = run(library.client, "mediaLibrary.browse", {{"folder", library.dir.path().u8string()}});
	const auto folder = [&around](const std::string& name) -> Json
	{
		for (const Json& each : around.at("folders"))
			if (each.at("name") == name)
				return each;
		return {};
	};
	CHECK(folder("loops").at("scanned") == true);
	CHECK(folder("loops").at("containsScanned") == true);
	CHECK(folder("elsewhere").at("scanned") == false);
	CHECK(folder("elsewhere").at("containsScanned") == false);

	// A text search comes before the limit.
	browsed = run(library.client, "mediaLibrary.browse", {{"folder", loops}, {"text", "rim or broken"}, {"limit", 1}});
	CHECK(browsed.at("total") == 2);
	REQUIRE(browsed.at("files").size() == 1);
	CHECK(browsed.at("files").at(0).at("name") == "broken.wav");
	CHECK(browsed.at("folders").empty());
	browsed = run(library.client, "mediaLibrary.browse", {{"folder", loops}, {"text", "DEEP"}});
	CHECK(browsed.at("folders").size() == 1);
	CHECK(browsed.at("total") == 0);

	library.scanned(run(library.client, "mediaLibrary.addFavorite", {{"folder", loops}, {"name", "My Loops"}}));
	CHECK(run(library.client, "mediaLibrary.get").at("favorites") ==
		Json::array({{{"name", "My Loops"}, {"folder", loops}}}));
	Json start = run(library.client, "mediaLibrary.browse");
	CHECK(start.at("folder").is_null());
	CHECK(start.at("folders").at(0) ==
		Json{{"name", "My Loops"}, {"path", loops}, {"scanned", true}, {"within", false}, {"containsScanned", true}});
	run(library.client, "mediaLibrary.removeFavorite", {{"folder", loops}});
	CHECK(run(library.client, "mediaLibrary.get").at("favorites").empty());
	CHECK(library.names().size() == 4);
	CHECK_FALSE(library.client.call("mediaLibrary.removeFavorite", {{"folder", loops}}).ok());

	start = run(library.client, "mediaLibrary.browse");
	CHECK_FALSE(start.at("folders").empty());
}

TEST_CASE("browsing says of a folder that a scanned folder is in it", "[integration]")
{
	Library library;
	// A favorite two folders down, whose folder no scan covers: the folders around it are the way to it (p. 807).
	library.scanned(run(library.client, "mediaLibrary.addFavorite", {{"folder", library.path("deep")}}));
	const auto folder = [](const Json& browsed, const std::string& name) -> Json
	{
		for (const Json& each : browsed.at("folders"))
			if (each.at("name") == name)
				return each;
		return {};
	};
	const Json browsed = run(library.client, "mediaLibrary.browse", {{"folder", library.loops.u8string()}});
	CHECK(folder(browsed, "deep").at("scanned") == true);
	CHECK(folder(browsed, "deep").at("within") == false);
	CHECK(folder(browsed, "deep").at("containsScanned") == true);
	// The favorite's own folder is around the scanned one, and neither scanned nor in a scan.
	const Json around = run(library.client, "mediaLibrary.browse", {{"folder", library.dir.path().u8string()}});
	CHECK(folder(around, "loops").at("scanned") == false);
	CHECK(folder(around, "loops").at("within") == false);
	CHECK(folder(around, "loops").at("containsScanned") == true);
}

TEST_CASE("the library's media types: loops of slices, MIDI loops, patterns, presets, video and project files",
	"[integration]")
{
	Library library;
	// The media types of the Show Media Types selector (reference manual p. 781) beside the audio and MIDI files.
	writeMidi(library.loops / "Groove.midiloop"); // read like a MIDI file
	writeText(library.loops / "Beat.patternbank");
	writeText(library.loops / "Quiet.trackpreset");
	writeText(library.loops / "Verb.vstpreset");
	writeText(library.loops / "Glue.strippreset");
	writeText(library.loops / "Master.fxchainpreset");
	writeText(library.loops / "Clip.mov");        // a video file, listed even unreadable
	writeText(library.loops / "Song.dawproject"); // a project file
	writeText(library.loops / "notes.txt");       // not a media file
	CHECK(library.scan(library.loops) == Json{{"added", 12}, {"changed", 0}, {"removed", 0}, {"unreadable", 1}});

	const auto types = [&library](const std::string& name)
	{
		const Json result = run(library.client, "mediaLibrary.search", {{"text", name}});
		for (const Json& file : result.at("files"))
			if (file.at("name") == name)
				return file.at("type").get<std::string>();
		return std::string();
	};
	CHECK(types("Groove.mid") == "midi");
	CHECK(types("Groove.midiloop") == "midiloop");
	CHECK(types("Beat.patternbank") == "pattern");
	CHECK(types("Quiet.trackpreset") == "trackpreset");
	CHECK(types("Verb.vstpreset") == "pluginpreset");
	CHECK(types("Glue.strippreset") == "strippreset");
	CHECK(types("Master.fxchainpreset") == "fxchainpreset");
	CHECK(types("Clip.mov") == "video");
	CHECK(types("Song.dawproject") == "project");
	CHECK(types("notes.txt").empty());

	// All types come by default; one type filters; the video file is listed without a length, the MIDI loop with one.
	CHECK(run(library.client, "mediaLibrary.search").at("total") == 12);
	CHECK(library.names({{"types", {"video"}}}) == Names{"Clip.mov"});
	CHECK(library.names({{"types", {"pattern", "pluginpreset"}}}) == Names{"Beat.patternbank", "Verb.vstpreset"});
	const Json files = run(library.client, "mediaLibrary.search").at("files");
	for (const Json& file : files)
	{
		if (file.at("name") == "Clip.mov")
		{
			CHECK(file.at("type") == "video");
			CHECK_FALSE(file.contains("length"));
		}
		if (file.at("name") == "Groove.midiloop")
			CHECK(file.at("type") == "midiloop");
	}
	// A MIDI loop's length and tempo are read like a MIDI file's.
	const Json loop = run(library.client, "mediaLibrary.search", {{"text", "midiloop"}}).at("files").at(0);
	CHECK(loop.at("length") == 3.0);
	CHECK(loop.at("attributes") == Json{{"tempo", 60.0}});

	// Browsing shows them too, with their type.
	const Json browsed = run(library.client, "mediaLibrary.browse", {{"folder", library.loops.u8string()}});
	const auto browsedType = [&browsed](const std::string& name)
	{
		for (const Json& file : browsed.at("files"))
			if (file.at("name") == name)
				return file.at("type").get<std::string>();
		return std::string();
	};
	CHECK(browsedType("Beat.patternbank") == "pattern");
	CHECK(browsedType("Clip.mov") == "video");
	CHECK(browsed.at("total") == 11); // notes.txt isn't one
}

TEST_CASE("the library deletes the files it is asked to, from the disk and from itself", "[integration]")
{
	Library library;
	library.scan(library.loops);
	library.tag({library.path("Drums 01.wav")}, {{"category", "Drums"}});
	const std::string drums = library.path("Drums 01.wav");
	// A file that another program deleted meanwhile, and a folder: the first is gone as it was asked, the folder can't
	// be removed empty, so it stays and says so.
	const std::string elsewhere = library.path("Elsewhere.wav");
	const std::string folder = library.path("deep");
	const Json deleted =
		run(library.client, "mediaLibrary.deleteFiles", {{"files", Json::array({drums, elsewhere, folder})}});
	CHECK(deleted.at("deleted") == Json::array({drums, elsewhere}));
	CHECK(deleted.at("failed") == Json::array({folder}));
	CHECK(!fs::exists(fs::u8path(drums)));
	CHECK(!fs::exists(fs::u8path(elsewhere)));
	// The folder and what it holds stay, as does the rest of the library, without the file's attributes.
	CHECK(fs::exists(library.loops / "deep" / "Bass.wav"));
	CHECK(library.names() == Names{"Bass.wav", "Groove.mid", "Snare-Rim.wav"});
	CHECK(run(library.client, "mediaLibrary.get").at("files") == 3);
	CHECK(run(library.client, "mediaLibrary.search", {{"text", "drums"}}).at("total") == 0);
	// A folder stays, empty or not, and so does a file of a type that the library doesn't list: the command deletes
	// media files only, and says which ones it left.
	const fs::path empty = library.loops / "empty";
	fs::create_directories(empty);
	const std::string notes = library.path("notes.txt");
	const Json kept =
		run(library.client, "mediaLibrary.deleteFiles", {{"files", Json::array({empty.u8string(), notes})}});
	CHECK(kept.at("deleted").empty());
	CHECK(kept.at("failed") == Json::array({empty.u8string(), notes}));
	CHECK(kept.at("used").empty());
	CHECK(fs::is_directory(empty));
	CHECK(fs::exists(fs::u8path(notes)));
	// The command takes media files only, at least one of them.
	CHECK_FALSE(library.client.call("mediaLibrary.deleteFiles").ok());
	CHECK_FALSE(library.client.call("mediaLibrary.deleteFiles", {{"files", Json::array()}}).ok());
}

#ifndef _WIN32
TEST_CASE("the media library keeps a file that it can't look at, with its attributes", "[integration]")
{
	// A folder without access hides the files in it from the check that says whether they are there: they are still
	// there, so they don't count as deleted and keep what the library has of them.
	Library library;
	library.scan(library.loops);
	const fs::path locked = library.loops / "locked";
	writeAudio(locked / "Take.wav", 4800);
	CHECK(library.scan(library.loops).at("added") == 1);
	const std::string take = (locked / "Take.wav").u8string();
	library.tag({take}, {{"category", "Takes"}});
	fs::permissions(locked, fs::perms::none);
	std::error_code error;
	if (fs::exists(fs::u8path(take), error) || !error)
	{
		fs::permissions(locked, fs::perms::owner_all);
		SKIP("the folder can be searched here anyway, e.g. by root");
	}
	const Json kept = run(library.client, "mediaLibrary.deleteFiles", {{"files", Json::array({take})}});
	fs::permissions(locked, fs::perms::owner_all); // before a check can end the test, so that the folder can go
	CHECK(kept.at("deleted").empty());
	CHECK(kept.at("failed") == Json::array({take}));
	CHECK(kept.at("used").empty());
	CHECK(fs::exists(fs::u8path(take)));
	CHECK(run(library.client, "mediaLibrary.get").at("files") == 5);
	CHECK(library.names({{"filters", {{{"attribute", "category"}, {"values", {"Takes"}}}}}}) == Names{"Take.wav"});
}
#endif
