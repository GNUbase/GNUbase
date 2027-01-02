// SPDX-License-Identifier: GPL-3.0-or-later
// Project handling (#77, docs/features/project-files.md): save, save as, save new version, revert, auto save, recent
// projects and templates through the engine API, which MCP and Lua use as they are, and the File menu and the start
// screen in the app's UI.
#include "engine/dawproject/dawproject.h"
#include "engine/engine.h"
#include "platform/audio/dummydevice.h"
#include "platform/log.h"
#include "testutils/commandholds.h"
#include "testutils/heldjob.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/enginebinding.h"
#include "ui/widgets.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/ObserverPtr.h>
#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

using namespace gnubase::engine;
namespace test = gnubase::test;
namespace fs = std::filesystem;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::waitForEvent;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		REQUIRE(!result.ok());
		return result.error;
	}

	std::string utf8(const fs::path& path)
	{
		return path.u8string();
	}

	// Whether a file of that name can be made: on Windows 10 a name that Windows keeps for a device is the device also
	// with an extension (NUL.dawproject), and Windows drops the dots at the end of a name ("..." is its folder), so
	// that the cases for such names only run where they are files (#798).
	bool canBeFile(const fs::path& file)
	{
		std::ofstream(file) << "x";
		std::error_code error;
		const bool plain = fs::is_regular_file(file, error);
		if (plain) // never anything else: on Windows, "..." would name the folder
			fs::remove(file, error);
		return plain;
	}

	bool modified(Client& client)
	{
		return run(client, "project.revision").at("modified").get<bool>();
	}

	size_t trackCount(Client& client)
	{
		return run(client, "project.get").at("tracks").size();
	}

	std::vector<std::string> recent(Client& client)
	{
		std::vector<std::string> files;
		const Json projects = run(client, "project.recent").at("projects");
		for (const Json& project : projects)
			files.push_back(project.at("file").get<std::string>());
		return files;
	}

	// A second more than the auto save interval (project.autoSaveInterval): a due auto save takes the time when it
	// runs, a moment after the clock's tick, as the time of the last one.
	constexpr auto g_pastInterval = std::chrono::minutes(15) + std::chrono::seconds(1);

	// How many failed auto saves the engine's error log has.
	size_t loggedFailures(const fs::path& logFile)
	{
		gnubase::logging::flush();
		const std::string text = test::readText(logFile);
		const std::string failure = "project.autoSave failed";
		size_t count = 0;
		for (size_t at = text.find(failure); at != std::string::npos; at = text.find(failure, at + 1))
			++count;
		return count;
	}

	// project.autoSave in engine.commandLog.
	Json autoSaveLog(Client& client)
	{
		Json entries = Json::array();
		const Json log = run(client, "engine.commandLog");
		for (const Json& entry : log.at("commands"))
			if (entry.at("command") == "project.autoSave")
				entries.push_back(entry);
		return entries;
	}

	// Puts a folder, with a file in it, in the place of the temporary file that saving writes before it renames it to
	// file: saving fails, and can't remove the folder afterwards, so it fails again for the same reason.
	void blockSaving(const fs::path& file)
	{
		const fs::path folder = fs::u8path(file.u8string() + ".saving");
		fs::create_directories(folder);
		std::ofstream(folder / "blocked") << "not a temporary file";
	}

	// A second audio backend for the start screen's Audio Driver select to choose from: a device that opens as a
	// dummy one, under its own id.
	class TestDevice final : public gnubase::audio::DummyDevice
	{
	public:
		using DummyDevice::DummyDevice;
		gnubase::audio::DeviceInfo info() const override
		{
			auto info = DummyDevice::info();
			info.id = "test";
			return info;
		}
	};

	class TestBackend final : public gnubase::audio::Backend
	{
	public:
		std::string name() const override { return "test"; }
		std::vector<gnubase::audio::DeviceInfo> devices() override
		{
			auto info = TestDevice(gnubase::audio::DeviceFormat{}, 0).info();
			info.name = "Test device";
			return {info};
		}
		std::unique_ptr<gnubase::audio::Device> open(const gnubase::audio::DeviceConfig& config) override
		{
			if (config.device == "gone")
				throw gnubase::audio::DeviceError("the test backend has no device gone");
			return std::make_unique<TestDevice>(gnubase::audio::DeviceFormat{}, 0);
		}
	};

	// Collects project.autoSaved and project.autoSaveFailed, which the engine's own auto saves announce.
	class AutoSaveEvents
	{
	public:
		explicit AutoSaveEvents(Engine& engine)
			: m_listener(engine,
				  [this](const Event& event)
				  {
					  if (event.name != "project.autoSaved" && event.name != "project.autoSaveFailed")
						  return;
					  const std::scoped_lock lock(m_mutex);
					  m_names.push_back(event.name);
					  m_last = event.data;
				  })
		{
		}

		// The names of the events so far, once the commands queued before, such as the engine's auto saves, ran.
		std::vector<std::string> names(Client& client)
		{
			run(client, "engine.commandLog"); // runs after them
			const std::scoped_lock lock(m_mutex);
			return m_names;
		}

		// The last event's data, once the commands queued before ran.
		Json last(Client& client)
		{
			run(client, "engine.commandLog");
			const std::scoped_lock lock(m_mutex);
			return m_last;
		}

	private:
		std::mutex m_mutex;
		std::vector<std::string> m_names;
		Json m_last;
		Listener m_listener; // last, so that it stops before the rest goes
	};
}

TEST_CASE(
	"save without a path saves to the project's file, and the project knows whether it changed since", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	CHECK(!modified(client)); // a new project
	CHECK_THAT(reject(client, "project.save"), ContainsSubstring("no file"));

	run(client, "track.add", {{"type", "audio"}});
	CHECK(modified(client));
	const fs::path file = dir.path() / "Song" / "Song.dawproject";
	fs::create_directories(file.parent_path());
	run(client, "project.save", {{"path", utf8(file)}}); // save as
	CHECK(!modified(client));
	CHECK(run(client, "project.location").at("file") == utf8(fs::absolute(file)));

	run(client, "track.add", {{"type", "midi"}});
	CHECK(modified(client));
	run(client, "project.save"); // save
	CHECK(!modified(client));
	run(client, "project.new");
	CHECK(!modified(client));
	run(client, "project.load", {{"path", utf8(file)}});
	CHECK(trackCount(client) == 2);
	CHECK(!modified(client));
}

TEST_CASE("save new version saves under the next free number and goes on with it", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	CHECK_THAT(reject(client, "project.saveNewVersion"), ContainsSubstring("no file"));

	const fs::path file = dir.path() / "My Project.dawproject";
	run(client, "project.save", {{"path", utf8(file)}});
	run(client, "track.add", {{"type", "audio"}});
	const Json first = run(client, "project.saveNewVersion");
	CHECK(first.at("file") == utf8(fs::absolute(dir.path() / "My Project-01.dawproject")));
	CHECK(run(client, "project.location").at("file") == first.at("file"));
	CHECK(!modified(client));

	// From a version, the next number of the same name, after the highest one there.
	fs::copy_file(file, dir.path() / "My Project-05.dawproject");
	CHECK(run(client, "project.saveNewVersion").at("file") ==
		utf8(fs::absolute(dir.path() / "My Project-06.dawproject")));
	CHECK(fs::exists(file)); // the original stays

	// A number too long for a version is part of another name, and doesn't keep the next version from being saved.
	fs::copy_file(file, dir.path() / "My Project-12345678901.dawproject");
	CHECK(run(client, "project.saveNewVersion").at("file") ==
		utf8(fs::absolute(dir.path() / "My Project-07.dawproject")));

	// Versions whose name or extension is written in another case count too: the file systems of Windows and macOS
	// don't tell them apart, so the next version would overwrite them there.
	fs::copy_file(file, dir.path() / "My Project-08.DAWPROJECT");
	CHECK(run(client, "project.saveNewVersion").at("file") ==
		utf8(fs::absolute(dir.path() / "My Project-09.dawproject")));
	fs::copy_file(file, dir.path() / "MY PROJECT-10.dawproject");
	CHECK(run(client, "project.saveNewVersion").at("file") ==
		utf8(fs::absolute(dir.path() / "My Project-11.dawproject")));

	// Only .dawproject, in any case, is the extension that a version replaces: a file saved through the API under a
	// name with a dot is numbered from its whole name.
	run(client, "project.save", {{"path", utf8(dir.path() / "Song v2.1")}});
	CHECK(
		run(client, "project.saveNewVersion").at("file") == utf8(fs::absolute(dir.path() / "Song v2.1-01.dawproject")));
	run(client, "project.save", {{"path", utf8(dir.path() / "Mix-03.DAWPROJECT")}});
	CHECK(run(client, "project.saveNewVersion").at("file") == utf8(fs::absolute(dir.path() / "Mix-04.dawproject")));

	// Dots and spaces at the end of a file's name, which project.save keeps on Linux and macOS while Windows drops
	// them, aren't part of its versions' name, nor is the extension before them (#706).
	run(client, "project.save", {{"path", utf8(dir.path() / "Take.dawproject.")}});
	CHECK(run(client, "project.saveNewVersion").at("file") == utf8(fs::absolute(dir.path() / "Take-01.dawproject")));
	run(client, "project.save", {{"path", utf8(dir.path() / "Take. .")}});
	CHECK(run(client, "project.saveNewVersion").at("file") == utf8(fs::absolute(dir.path() / "Take-02.dawproject")));
	// A name whose last characters before where the extension would be aren't all ASCII: the comparison mustn't cut
	// one of them in two, which Windows can't take for a path.
	run(client, "project.save", {{"path", utf8(dir.path() / fs::u8path(u8"Für Elise v2"))}});
	CHECK(run(client, "project.saveNewVersion").at("file") ==
		utf8(fs::absolute(dir.path() / fs::u8path(u8"Für Elise v2-01.dawproject"))));

	// The folder scan folds ASCII letters only, but the file systems of Windows and macOS also fold others: "übung-01"
	// is "Übung-01" there, so the next version steps past it instead of overwriting it. On Linux they are two files,
	// and "Übung-01" is free.
	const fs::path lower = dir.path() / fs::u8path(u8"übung-01.dawproject");
	fs::copy_file(file, lower);
	const bool folds = fs::exists(dir.path() / fs::u8path(u8"Übung-01.dawproject"));
	run(client, "project.save", {{"path", utf8(dir.path() / fs::u8path(u8"Übung.dawproject"))}});
	CHECK(run(client, "project.saveNewVersion").at("file") ==
		utf8(fs::absolute(dir.path() / fs::u8path(folds ? u8"Übung-02.dawproject" : u8"Übung-01.dawproject"))));
	CHECK(test::readText(lower) == test::readText(file)); // not overwritten

	// Each version has the project as it was.
	run(client, "project.load", {{"path", utf8(file)}});
	CHECK(trackCount(client) == 0);
	run(client, "project.load", {{"path", first.at("file")}});
	CHECK(trackCount(client) == 1);
}

TEST_CASE("revert goes back to the project as it was last saved", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	CHECK_THAT(reject(client, "project.revert"), ContainsSubstring("no file"));

	const fs::path file = dir.path() / "Song.dawproject";
	run(client, "track.add", {{"type", "audio"}});
	run(client, "project.save", {{"path", utf8(file)}});
	run(client, "track.add", {{"type", "audio"}});
	run(client, "track.add", {{"type", "audio"}});
	CHECK(trackCount(client) == 3);

	run(client, "project.revert");
	CHECK(trackCount(client) == 1);
	CHECK(!modified(client));
	CHECK(run(client, "history.get").at("steps").empty()); // as after loading
	CHECK(run(client, "project.location").at("file") == utf8(fs::absolute(file)));
}

TEST_CASE(
	"auto save keeps copies of a changed project in its Auto Saves folder, the oldest overwritten", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "settings.set", {{"key", "project.autoSaveFiles"}, {"value", 2}});

	// An untitled project goes to the settings folder's Auto Saves, named after the project and the number of its
	// series (see the next test).
	CHECK(run(client, "project.autoSave").at("file").is_null()); // nothing changed
	run(client, "track.add", {{"type", "audio"}});
	CHECK(run(client, "project.autoSave").at("file") ==
		utf8(dir.path() / "settings" / "Auto Saves" / "Untitled1-01.bak"));
	CHECK(run(client, "project.autoSave").at("file").is_null()); // nothing changed since
	CHECK(modified(client));                                     // an auto save doesn't save the project

	const fs::path file = dir.path() / "Song" / "Song.dawproject";
	fs::create_directories(file.parent_path());
	run(client, "project.save", {{"path", utf8(file)}});
	const fs::path autoSaves = dir.path() / "Song" / "Auto Saves";
	std::vector<std::string> saved;
	for (int i = 0; i < 3; ++i)
	{
		run(client, "track.add", {{"type", "audio"}});
		saved.push_back(run(client, "project.autoSave").at("file").get<std::string>());
	}
	CHECK(saved[0] == utf8(autoSaves / "Song-01.bak"));
	CHECK(saved[1] == utf8(autoSaves / "Song-02.bak"));
	CHECK(saved[2] == saved[0]); // the oldest of the two
	CHECK(!fs::exists(autoSaves / "Song-03.bak"));

	// An auto save opens with the project as it was then, but without a file and unsaved, so that saving asks for a
	// path instead of overwriting the auto save; it isn't a recent project.
	run(client, "project.load", {{"path", saved[2]}});
	CHECK(trackCount(client) == 4);
	CHECK(run(client, "project.location").at("file").is_null());
	CHECK(modified(client));
	CHECK(recent(client) == std::vector<std::string>{utf8(fs::absolute(file))});
	CHECK_THAT(reject(client, "project.save"), ContainsSubstring("no file"));

	// Due auto saves, as the engine checks every half a minute: only when on and the interval has passed.
	run(client, "track.add", {{"type", "audio"}});
	CHECK(run(client, "project.autoSave", {{"due", true}}).at("file").is_null()); // just loaded
	run(client, "settings.set", {{"key", "project.autoSave"}, {"value", false}});
	CHECK(run(client, "project.autoSave", {{"due", true}}).at("file").is_null());
}

TEST_CASE("files written during a selection solo keep the solo states from before it", "[integration]")
{
	// Play Selection Solo and Loop Selection Solo solo the selected tracks only while they play (#2747).
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json first = run(client, "track.add", {{"type", "midi"}});
	const Json second = run(client, "track.add", {{"type", "midi"}});
	run(client, "channel.set", {{"channel", second.at("channel").at("id").get<ObjectId>()}, {"solo", true}});
	// A chain to flatten into a new project.
	const Json event = run(client, "arranger.add", {{"position", 0}, {"end", 4800}});
	run(client, "arranger.setChain", {{"steps", {{{"event", event.at("event").at("id")}}}}});
	const auto solos = [&client]
	{
		std::vector<bool> states;
		const Json project = run(client, "project.get");
		for (const Json& channel : project.at("channels"))
			states.push_back(channel.at("solo").get<bool>());
		return states;
	};
	const std::vector<bool> before = solos();
	REQUIRE(before.size() == 2);
	const fs::path file = dir.path() / "Song" / "Song.dawproject";
	fs::create_directories(file.parent_path());
	run(client, "project.save", {{"path", utf8(file)}});
	run(client, "transport.setSelection",
		{{"start", 4800}, {"end", 9600}, {"tracks", Json::array({first.at("track").at("id")})}});
	run(client, "transport.playProjectRange", {{"action", "loopSelectionSolo"}});
	const std::vector<bool> soloed = solos();
	REQUIRE(soloed != before);

	// Saving during the loop writes the states from before it, and the project doesn't count as changed by it.
	run(client, "project.save");
	CHECK(!modified(client));
	CHECK(solos() == soloed); // the loop goes on as it was
	const Json flattened = run(client, "arranger.flatten",
		{{"destination", "newProject"}, {"folder", utf8(dir.path() / "Flattened")}, {"useChainName", true}});
	REQUIRE(flattened.at("projects").size() == 1);
	CHECK(solos() == soloed);
	run(client, "track.add", {{"type", "audio"}});
	const std::string autoSave = run(client, "project.autoSave").at("file").get<std::string>();
	const fs::path versions = dir.path() / "Song" / "Song-01.dawproject";
	CHECK(run(client, "project.saveNewVersion").at("file") == utf8(versions));
	run(client, "project.saveTemplate", {{"name", "Solo"}});
	const Json backup = run(client, "project.backup", {{"folder", utf8(dir.path() / "Backup")}, {"name", "Backup"}});
	const Json finished = test::waitForJob(client, backup.at("job").at("id").get<uint64_t>());
	REQUIRE(finished.at("state") == "done");
	run(client, "transport.stop");
	CHECK(solos() == std::vector<bool>{before[0], before[1], false});
	CHECK(!modified(client)); // the new version saved the track added after the save

	// Every file has the solo states of before the playback.
	const std::vector<fs::path> written = {file, fs::u8path(autoSave), versions,
		dir.path() / "settings" / "Project Templates" / "Solo.dawproject", dir.path() / "Backup" / "Backup.dawproject",
		fs::u8path(flattened.at("projects")[0].at("file").get<std::string>())};
	for (const fs::path& path : written)
	{
		INFO(utf8(path));
		REQUIRE(fs::exists(path));
		run(client, "project.load", {{"path", utf8(path)}});
		const std::vector<bool> loaded = solos();
		REQUIRE(loaded.size() >= 2);
		CHECK(loaded[0] == before[0]);
		CHECK(loaded[1] == before[1]);
	}
}

TEST_CASE("each untitled project auto saves in a series of its own, which the next one leaves alone", "[integration]")
{
	// As the reference numbers unsaved projects one by one (UntitledX-xx, manual pp. 134, 1608), so that working on one
	// doesn't overwrite the auto saves of another, which may be the one the user wants to recover (#635).
	const test::TempDir dir;
	const fs::path autoSaves = dir.path() / "settings" / "Auto Saves";
	const auto autoSave = [](Client& client)
	{
		run(client, "track.add", {{"type", "audio"}});
		return run(client, "project.autoSave").at("file").get<std::string>();
	};
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
		Client client(engine);
		run(client, "settings.set", {{"key", "project.autoSaveFiles"}, {"value", 2}});
		CHECK(autoSave(client) == utf8(autoSaves / "Untitled1-01.bak"));
		CHECK(autoSave(client) == utf8(autoSaves / "Untitled1-02.bak"));
		CHECK(autoSave(client) == utf8(autoSaves / "Untitled1-01.bak")); // its own series takes turns

		run(client, "project.new");
		CHECK(autoSave(client) == utf8(autoSaves / "Untitled2-01.bak"));
		CHECK(autoSave(client) == utf8(autoSaves / "Untitled2-02.bak"));
		CHECK(autoSave(client) == utf8(autoSaves / "Untitled2-01.bak"));

		// Renamed, it starts a series of its new name.
		run(client, "project.set", {{"name", "Demo"}});
		CHECK(autoSave(client) == utf8(autoSaves / "Demo1-01.bak"));
	}
	const std::string first = test::readText(autoSaves / "Untitled1-01.bak");
	const std::string second = test::readText(autoSaves / "Untitled1-02.bak");

	// After a restart, and for a project opened from an auto save, the series on disk stay as they are, also one whose
	// name is in other case, as the file systems of Windows and macOS don't tell it apart.
	fs::copy_file(autoSaves / "Untitled1-02.bak", autoSaves / "UNTITLED3-04.BAK");
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	CHECK(autoSave(client) == utf8(autoSaves / "Untitled4-01.bak"));
	run(client, "project.load", {{"path", utf8(autoSaves / "Untitled1-01.bak")}});
	CHECK(autoSave(client) == utf8(autoSaves / "Untitled5-01.bak"));
	CHECK(test::readText(autoSaves / "Untitled1-01.bak") == first);
	CHECK(test::readText(autoSaves / "Untitled1-02.bak") == second);

	// Saved, it auto saves next to its file, and its untitled series goes (#2142); untitled again, it starts a new
	// series, which takes the number that became free.
	run(client, "project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	CHECK(!fs::exists(autoSaves / "Untitled5-01.bak"));
	CHECK(fs::exists(autoSaves / "Untitled4-01.bak"));
	CHECK(autoSave(client) == utf8(dir.path() / "Auto Saves" / "Song-01.bak"));
	run(client, "project.new");
	CHECK(autoSave(client) == utf8(autoSaves / "Untitled5-01.bak"));
}

TEST_CASE("untitled projects' auto saves go a week after they were written, or once their project is saved as a file",
	"[integration]")
{
	// The reference manual (pp. 134, 1608) only rotates the files of a series; nothing else would ever delete the
	// series of untitled projects that the user didn't save (#2142).
	const test::TempDir dir;
	const fs::path autoSaves = dir.path() / "settings" / "Auto Saves";
	fs::create_directories(autoSaves);
	const auto write = [&autoSaves](const std::string& name, std::chrono::hours age)
	{
		const fs::path file = autoSaves / name;
		std::ofstream(file) << "auto save";
		fs::last_write_time(file, fs::file_time_type::clock::now() - age);
	};
	write("Untitled1-01.bak", std::chrono::hours(24 * 8)); // older than a week
	write("Untitled1-02.bak", std::chrono::hours(24 * 6)); // younger, still worth recovering
	write("Untitled-03.bak", std::chrono::hours(24 * 8));  // the files of every untitled project before #635
	write("Demo2-01.bak", std::chrono::hours(24 * 30));
	write("notes.txt", std::chrono::hours(24 * 30)); // not an auto save

	// At the first auto save of an untitled project, the old ones go.
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "track.add", {{"type", "audio"}});
	CHECK(run(client, "project.autoSave").at("file") == utf8(autoSaves / "Untitled2-01.bak"));
	CHECK(!fs::exists(autoSaves / "Untitled1-01.bak"));
	CHECK(fs::exists(autoSaves / "Untitled1-02.bak"));
	CHECK(!fs::exists(autoSaves / "Untitled-03.bak"));
	CHECK(!fs::exists(autoSaves / "Demo2-01.bak"));
	CHECK(fs::exists(autoSaves / "notes.txt"));

	// Saved as a file, its whole series goes, not the others.
	run(client, "track.add", {{"type", "audio"}});
	CHECK(run(client, "project.autoSave").at("file") == utf8(autoSaves / "Untitled2-02.bak"));
	run(client, "project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	CHECK(!fs::exists(autoSaves / "Untitled2-01.bak"));
	CHECK(!fs::exists(autoSaves / "Untitled2-02.bak"));
	CHECK(fs::exists(autoSaves / "Untitled1-02.bak"));
}

TEST_CASE("auto saves are named after the project file as its versions are", "[integration]")
{
	// After the whole name of a file without the .dawproject extension, so that "Mix v2.1" and "Mix v2.2" don't share
	// theirs, and without dots and spaces at its end and the extension before them (#706), as Save New Version does.
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const std::vector<std::pair<std::string, std::string>> named{{"Mix v2.1", "Mix v2.1-01.bak"},
		{"Mix v2.2", "Mix v2.2-01.bak"}, {"Take.DAWPROJECT. ", "Take-01.bak"},
		{u8"Für Elise v2", u8"Für Elise v2-01.bak"}};
	for (const auto& [name, autoSave] : named)
	{
		INFO(name);
		run(client, "project.save", {{"path", utf8(dir.path() / fs::u8path(name))}});
		run(client, "track.add", {{"type", "audio"}});
		CHECK(run(client, "project.autoSave").at("file") == utf8(dir.path() / "Auto Saves" / fs::u8path(autoSave)));
	}
}

TEST_CASE("a project file named only of dots has the versions and auto saves of Untitled", "[integration]")
{
	// projectFileStem's fallback for a name with nothing left once the dots at its end go (#798). Linux and macOS
	// keep such a name; Windows can't make the file.
	const test::TempDir dir;
	const fs::path file = dir.path() / "...";
	if (!canBeFile(file))
	{
		WARN("A file can't be named \"...\" here: the fallback isn't checked.");
		return;
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "project.save", {{"path", utf8(file)}});
	run(client, "track.add", {{"type", "audio"}});
	CHECK(run(client, "project.autoSave").at("file") == utf8(dir.path() / "Auto Saves" / "Untitled-01.bak"));
	CHECK(run(client, "project.saveNewVersion").at("file") == utf8(dir.path() / "Untitled-01.dawproject"));
}

TEST_CASE(
	"a loaded project's media folder and its name among the recent projects are named after its file", "[integration]")
{
	// As its versions, auto saves and backups are (#764, #798): after the whole name without the .dawproject extension
	// and the dots and spaces after it, so that "Mix v2.1" and "Mix v2.2" don't share "Mix v2 media".
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	test::writeWav(dir.path() / "take.wav", {std::vector<float>(480, 0.25f), 1, 48000});
	const Json media = run(client, "media.add", {{"path", utf8(dir.path() / "take.wav")}}).at("media").at("id");
	run(client, "clip.add", {{"media", media}});
	for (const char* named : {"Mix v2.1", "Mix v2.2"})
	{
		const std::string name = named;
		INFO(name);
		const fs::path file = dir.path() / fs::u8path(name);
		run(client, "project.save", {{"path", utf8(file)}}); // with the media in it
		run(client, "project.load", {{"path", utf8(file)}});
		CHECK(fs::is_directory(dir.path() / fs::u8path(name + " media")));
		const Json projects = run(client, "project.recent").at("projects");
		REQUIRE(!projects.empty());
		CHECK(projects[0].at("file") == utf8(fs::absolute(file)));
		CHECK(projects[0].at("name") == name);
	}
	CHECK(!fs::exists(dir.path() / "Mix v2 media"));
	const fs::path take = dir.path() / "Take.DAWPROJECT ";
	if (canBeFile(take))
	{
		run(client, "project.save", {{"path", utf8(take)}});
		run(client, "project.load", {{"path", utf8(take)}});
		CHECK(fs::is_directory(dir.path() / "Take media"));
		CHECK(run(client, "project.recent").at("projects")[0].at("name") == "Take");
	}
}

TEST_CASE("a project opened from an auto save goes on untitled, outside Auto Saves, until it is saved as a file",
	"[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const fs::path file = dir.path() / "Song" / "Song.dawproject";
	fs::create_directories(file.parent_path());
	run(client, "project.save", {{"path", utf8(file)}});
	run(client, "track.add", {{"type", "audio"}});
	const fs::path autoSave = dir.path() / "Song" / "Auto Saves" / "Song-01.bak";
	REQUIRE(run(client, "project.autoSave").at("file") == utf8(autoSave));

	// Also when the path names the auto save another way: with "." in it, or with other case, as the file systems of
	// Windows and macOS allow.
	const fs::path otherCase = dir.path() / "Other" / "auto saves" / "Other-01.BAK";
	fs::create_directories(otherCase.parent_path());
	fs::copy_file(autoSave, otherCase);
	for (const fs::path& path : {autoSave, dir.path() / "Song" / "Auto Saves" / "." / "Song-01.bak", otherCase})
	{
		INFO(utf8(path));
		run(client, "project.load", {{"path", utf8(path)}});
		CHECK(trackCount(client) == 1);
		const Json location = run(client, "project.location");
		CHECK(location.at("file").is_null());
		CHECK(location.at("mediaFolder").is_null()); // so media aren't copied to Auto Saves/Audio
		// The project file next to Auto Saves, which Save proposes (#635).
		CHECK(location.at("autoSaveOf") ==
			utf8(fs::absolute(path == otherCase ? dir.path() / "Other" / "Other.dawproject" : file)));
		CHECK(modified(client));
		CHECK_THAT(reject(client, "project.save"), ContainsSubstring("no file"));
		CHECK_THAT(reject(client, "project.revert"), ContainsSubstring("no file"));
		CHECK(recent(client) == std::vector<std::string>{utf8(fs::absolute(file))});
	}

	// Its next auto saves go where those of untitled projects go, not to Auto Saves/Auto Saves.
	run(client, "track.add", {{"type", "audio"}});
	CHECK(run(client, "project.autoSave").at("file") ==
		utf8(dir.path() / "settings" / "Auto Saves" / "Untitled1-01.bak"));
	CHECK(!fs::exists(autoSave.parent_path() / "Auto Saves"));

	// Saving it as the project file makes that its file again, with its folders.
	run(client, "project.save", {{"path", utf8(file)}});
	CHECK(run(client, "project.location").at("folder") == utf8(fs::absolute(file.parent_path())));
	CHECK(run(client, "project.location").at("autoSaveOf").is_null());
	CHECK(recent(client) == std::vector<std::string>{utf8(fs::absolute(file))});
	run(client, "track.add", {{"type", "audio"}});
	CHECK(run(client, "project.autoSave").at("file") == utf8(dir.path() / "Song" / "Auto Saves" / "Song-02.bak"));

	// The auto save of a project that never had a file, and one whose project file is gone, open untitled too: the
	// first belongs to no project file, the second still to the one it was made of. (Untitled1 went with the save.)
	run(client, "project.new");
	run(client, "track.add", {{"type", "midi"}});
	const fs::path untitled = dir.path() / "settings" / "Auto Saves" / "Untitled1-01.bak";
	REQUIRE(run(client, "project.autoSave").at("file") == utf8(untitled));
	fs::remove(file);
	for (const fs::path& path : {untitled, autoSave})
	{
		INFO(utf8(path));
		run(client, "project.load", {{"path", utf8(path)}});
		const Json location = run(client, "project.location");
		CHECK(location.at("file").is_null());
		CHECK(location.at("autoSaveOf") == (path == autoSave ? Json(utf8(fs::absolute(file))) : Json()));
		CHECK(modified(client));
	}
	CHECK(recent(client) == std::vector<std::string>{utf8(fs::absolute(file))});

	// A .bak elsewhere isn't an auto save: it opens as the project's file.
	const fs::path copy = dir.path() / "Song-01.bak";
	fs::copy_file(autoSave, copy);
	run(client, "project.load", {{"path", utf8(copy)}});
	CHECK(run(client, "project.location").at("file") == utf8(fs::absolute(copy)));
	CHECK(run(client, "project.location").at("autoSaveOf").is_null());
}

TEST_CASE("the engine auto saves a changed project on its own once the interval passed", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	AutoSaveEvents events(engine);
	const fs::path file = dir.path() / "Song.dawproject";
	const fs::path autoSave = dir.path() / "Auto Saves" / "Song-01.bak";
	run(client, "project.save", {{"path", utf8(file)}});
	run(client, "track.add", {{"type", "audio"}});

	// The engine checks every 30 seconds; the interval is 15 minutes since the project was saved.
	engine.advanceClock(std::chrono::minutes(14));
	CHECK(events.names(client).empty());
	CHECK(autoSaveLog(client).empty()); // checks that save nothing stay out of the log
	engine.advanceClock(std::chrono::minutes(1) + std::chrono::seconds(1));
	CHECK(events.names(client) == std::vector<std::string>{"project.autoSaved"});
	CHECK(fs::is_regular_file(autoSave));
	const Json log = autoSaveLog(client);
	REQUIRE(log.size() == 1);
	CHECK(log[0].at("client") == "engine");
	CHECK(log[0].at("parameters") == Json{{"due", true}});
	CHECK(!log[0].contains("error"));
	CHECK(modified(client)); // an auto save isn't a save

	// Nothing changed since: the next interval saves nothing.
	engine.advanceClock(g_pastInterval);
	CHECK(events.names(client).size() == 1);
	CHECK(autoSaveLog(client).size() == 1);

	// Off, nothing is saved however long it waits.
	run(client, "settings.set", {{"key", "project.autoSave"}, {"value", false}});
	run(client, "track.add", {{"type", "audio"}});
	engine.advanceClock(std::chrono::minutes(60));
	CHECK(events.names(client).size() == 1);
}

TEST_CASE("project.autoSaveInterval sets how long the engine waits before it auto saves", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	AutoSaveEvents events(engine);
	run(client, "settings.set", {{"key", "project.autoSaveInterval"}, {"value", 5}});
	run(client, "project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	run(client, "track.add", {{"type", "audio"}});

	engine.advanceClock(std::chrono::minutes(4));
	CHECK(events.names(client).empty());
	engine.advanceClock(std::chrono::minutes(1) + std::chrono::seconds(1));
	CHECK(events.names(client) == std::vector<std::string>{"project.autoSaved"});
	CHECK(fs::is_regular_file(dir.path() / "Auto Saves" / "Song-01.bak"));
}

TEST_CASE("a failing auto save waits for the next interval, is logged once and announces each failure", "[integration]")
{
	const test::TempDir dir;
	const fs::path logFile = dir.path() / "gnubase.log";
	const gnubase::logging::Session session(logFile);
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	AutoSaveEvents events(engine);
	const fs::path file = dir.path() / "Song.dawproject";
	const fs::path autoSaves = dir.path() / "Auto Saves";
	run(client, "project.save", {{"path", utf8(file)}});
	run(client, "track.add", {{"type", "audio"}});

	// A file in the place of the Auto Saves folder: the folder can't be made.
	std::ofstream(autoSaves) << "not a folder";
	engine.advanceClock(g_pastInterval);
	CHECK(events.names(client) == std::vector<std::string>{"project.autoSaveFailed"});
	CHECK(events.last(client).at("file") == utf8(autoSaves / "Song-01.bak"));
	CHECK(!events.last(client).at("error").get<std::string>().empty());
	CHECK(events.last(client).at("repeated") == false);
	Json log = autoSaveLog(client);
	REQUIRE(log.size() == 1);
	CHECK(log[0].contains("error"));
	CHECK(loggedFailures(logFile) == 1);

	// Not tried again every 30 seconds but after the interval, and only the first failure is in the log.
	engine.advanceClock(std::chrono::minutes(14));
	CHECK(events.names(client).size() == 1);
	engine.advanceClock(std::chrono::minutes(1) + std::chrono::seconds(1));
	CHECK(events.names(client) == std::vector<std::string>{"project.autoSaveFailed", "project.autoSaveFailed"});
	CHECK(events.last(client).at("repeated") == true);
	CHECK(autoSaveLog(client).size() == 1);
	for (size_t interval = 1; interval <= 10; ++interval)
	{
		engine.advanceClock(g_pastInterval);
		CHECK(events.names(client).size() == 2 + interval); // after the auto save ran, before the clock goes on
	}
	CHECK(autoSaveLog(client).size() == 1);
	CHECK(loggedFailures(logFile) == 1);

	// A client's own auto save is its command: it is in the log, and fails with the reason.
	CHECK(!reject(client, "project.autoSave").empty());
	CHECK(autoSaveLog(client).size() == 2);
	CHECK(events.names(client).size() == 13);

	// Once one succeeds, the next failure is logged again.
	fs::remove(autoSaves);
	engine.advanceClock(g_pastInterval);
	CHECK(events.names(client).back() == "project.autoSaved");
	CHECK(fs::is_regular_file(autoSaves / "Song-01.bak"));
	CHECK(autoSaveLog(client).size() == 3);
	fs::remove_all(autoSaves);
	std::ofstream(autoSaves) << "not a folder";
	run(client, "track.add", {{"type", "audio"}});
	engine.advanceClock(g_pastInterval);
	CHECK(events.names(client).back() == "project.autoSaveFailed");
	CHECK(events.last(client).at("repeated") == false);
	log = autoSaveLog(client);
	REQUIRE(log.size() == 4);
	CHECK(log[3].contains("error"));
	CHECK(loggedFailures(logFile) == 2);

	// So is the next failure after saving or opening the project.
	engine.advanceClock(g_pastInterval);
	CHECK(autoSaveLog(client).size() == 4);
	run(client, "project.save");
	run(client, "track.add", {{"type", "audio"}});
	engine.advanceClock(g_pastInterval);
	CHECK(autoSaveLog(client).size() == 5);
	CHECK(events.last(client).at("repeated") == false);
	engine.advanceClock(g_pastInterval);
	CHECK(autoSaveLog(client).size() == 5);
	run(client, "project.load", {{"path", utf8(file)}});
	run(client, "track.add", {{"type", "audio"}});
	engine.advanceClock(g_pastInterval);
	CHECK(autoSaveLog(client).size() == 6);
	CHECK(events.last(client).at("repeated") == false);
	CHECK(loggedFailures(logFile) == 4);
	CHECK(events.names(client).size() == 19);
}

TEST_CASE("a failing auto save is logged again when its reason changes, not when only its file does", "[integration]")
{
	const test::TempDir dir;
	const fs::path logFile = dir.path() / "gnubase.log";
	const gnubase::logging::Session session(logFile);
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	AutoSaveEvents events(engine);
	const fs::path file = dir.path() / "Song.dawproject";
	const fs::path autoSaves = dir.path() / "Auto Saves";
	run(client, "project.save", {{"path", utf8(file)}});
	run(client, "track.add", {{"type", "audio"}});

	// Auto Saves can't be made, twice.
	std::ofstream(autoSaves) << "not a folder";
	engine.advanceClock(g_pastInterval);
	CHECK(events.last(client).at("repeated") == false); // once the auto save ran, before the clock goes on
	engine.advanceClock(g_pastInterval);
	CHECK(events.names(client).size() == 2);
	CHECK(events.last(client).at("repeated") == true);
	CHECK(loggedFailures(logFile) == 1);

	// Then it can be made, but the auto save can't be written, as a folder is in the place of its temporary file:
	// another reason, which is logged and announced as new.
	fs::remove(autoSaves);
	blockSaving(autoSaves / "Song-01.bak");
	blockSaving(autoSaves / "Song-02.bak");
	engine.advanceClock(g_pastInterval);
	CHECK(events.names(client).size() == 3);
	CHECK(events.last(client).at("file") == utf8(autoSaves / "Song-01.bak"));
	CHECK(events.last(client).at("repeated") == false);
	CHECK(loggedFailures(logFile) == 2);
	CHECK(autoSaveLog(client).size() == 2);

	// The same reason for the next file in turn is no news: the error names the file, the reason doesn't.
	std::ofstream(autoSaves / "Song-01.bak") << "an earlier auto save";
	engine.advanceClock(g_pastInterval);
	CHECK(events.names(client).size() == 4);
	CHECK(events.last(client).at("file") == utf8(autoSaves / "Song-02.bak"));
	CHECK_THAT(events.last(client).at("error").get<std::string>(), ContainsSubstring("Song-02.bak"));
	CHECK(events.last(client).at("repeated") == true);
	CHECK(loggedFailures(logFile) == 2);
	CHECK(autoSaveLog(client).size() == 2);

	// Back to the first reason: logged again, as it isn't the last one logged.
	fs::remove_all(autoSaves);
	std::ofstream(autoSaves) << "not a folder";
	engine.advanceClock(g_pastInterval);
	CHECK(events.last(client).at("repeated") == false);
	CHECK(loggedFailures(logFile) == 3);
	CHECK(autoSaveLog(client).size() == 3);
}

// Only the engine starts and stops its clock; others read the time from it, and tests move it with advanceClock.
static_assert(std::is_same_v<decltype(std::declval<Engine&>().clock()), const gnubase::engine::Clock&>);

TEST_CASE("saved and opened projects are recent projects, newest first, until forgotten", "[integration]")
{
	const test::TempDir dir;
	const fs::path a = dir.path() / "A.dawproject";
	const fs::path b = dir.path() / "B.dawproject";
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
		Client client(engine);
		CHECK(recent(client).empty());
		run(client, "project.save", {{"path", utf8(a)}});
		run(client, "project.save", {{"path", utf8(b)}});
		run(client, "project.load", {{"path", utf8(a)}});
		CHECK(recent(client) == std::vector<std::string>{utf8(fs::absolute(a)), utf8(fs::absolute(b))});
		run(client, "project.autoSave"); // auto saves and templates aren't recent projects
		run(client, "project.saveTemplate", {{"name", "Empty"}});
		CHECK(recent(client).size() == 2);
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings"); // kept in the settings folder
	Client client(engine);
	fs::remove(b);
	const Json projects = run(client, "project.recent").at("projects");
	REQUIRE(projects.size() == 2);
	CHECK(projects[0].at("exists") == true);
	CHECK(projects[1].at("exists") == false); // still listed, so that the user sees it went

	CHECK(run(client, "project.forgetRecent", {{"file", utf8(fs::absolute(b))}}).at("projects").size() == 1);
	CHECK(recent(client) == std::vector<std::string>{utf8(fs::absolute(a))});
	run(client, "project.forgetRecent");
	CHECK(recent(client).empty());
}

TEST_CASE(
	"a project preview is a five-second stereo mixdown that the hub plays without opening the project", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 30}});
	constexpr size_t previewFrames = size_t{5} * 48000;
	constexpr size_t toneFrames = size_t{3} * 48000;
	const auto capture = [&client](int channel, size_t start, size_t frames)
	{
		return run(client, "audio.capture", {{"channel", channel}, {"start", start}, {"frames", frames}})
			.at("samples")
			.get<std::vector<float>>();
	};

	// A project with no audio has nothing to preview, and the preview needs a device and a stereo main mix.
	CHECK_THAT(reject(client, "project.createPreview"), ContainsSubstring("no audio"));
	const Json stereo = run(client, "audio.ports").at("mainMix");
	const Json surround = run(client, "bus.add", {{"direction", "output"}, {"format", "5.1"}}).at("bus").at("id");
	run(client, "bus.set", {{"bus", surround}, {"mainMix", true}});
	CHECK_THAT(reject(client, "project.createPreview"), ContainsSubstring("stereo"));
	run(client, "bus.set", {{"bus", stereo}, {"mainMix", true}});
	run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
	test::Audio audio;
	audio.channels = 2;
	audio.sampleRate = 48000;
	audio.samples.assign(toneFrames * 2, 0.5f);
	test::writeWav(dir.path() / "tone.wav", audio);
	const ObjectId media =
		run(client, "media.add", {{"path", utf8(dir.path() / "tone.wav")}}).at("media").at("id").get<ObjectId>();
	const ObjectId clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	const ObjectId track = run(client, "project.get").at("tracks").at(0).at("id").get<ObjectId>();
	run(client, "audioEvent.add",
		{{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0},
			{"length", static_cast<int64_t>(toneFrames)}});

	// The preview is five seconds of the main mix, from a middle section: the project is shorter, so from its start.
	CHECK(run(client, "project.preview") ==
		Json{{"available", false}, {"playing", false}, {"file", nullptr}, {"start", nullptr}});
	const Json created = run(client, "project.createPreview");
	CHECK(created.at("sampleRate") == 48000.0);
	CHECK(created.at("channels") == 2);
	CHECK(created.at("seconds") == 5.0);
	CHECK(run(client, "project.preview").at("available") == true);
	CHECK(modified(client)); // the file holds the preview now, so it is saved

	// The render that made the preview is its mixdown: the media plays from the start, then silence.
	const std::vector<float> mainLeft = capture(0, 0, previewFrames);
	const std::vector<float> mainRight = capture(1, 0, previewFrames);
	CHECK_THAT(mainLeft[0], Catch::Matchers::WithinAbs(0.5, 1e-6));
	CHECK(mainRight[0] == mainLeft[0]);
	CHECK(std::vector<float>(mainLeft.begin() + static_cast<std::ptrdiff_t>(size_t{4} * 48000), mainLeft.end()) ==
		std::vector<float>(48000, 0.0f)); // the media ends after 3 s

	// The preview is saved in the project file, and the recent projects say so.
	const fs::path file = fs::absolute(dir.path() / "Song.dawproject");
	run(client, "project.save", {{"path", utf8(file)}});
	const Json projects = run(client, "project.recent").at("projects");
	REQUIRE(!projects.empty());
	CHECK(projects.at(0).at("preview") == true);
	CHECK(run(client, "project.preview").at("available") == true);

	// The hub plays it without opening the project.
	run(client, "project.new");
	CHECK(run(client, "project.recent").at("projects").at(0).at("preview") == true);
	CHECK(run(client, "project.preview") ==
		Json{{"available", false}, {"playing", false}, {"file", nullptr}, {"start", nullptr}});
	const Json played = run(client, "project.playPreview", {{"file", utf8(file)}});
	CHECK(played.at("playing") == true);
	CHECK(played.at("seconds") == 5.0);
	CHECK(waitForEvent(client, "project.previewChanged",
		[&file](const Json& data) { return data.at("playing") == true && data.at("file") == utf8(file); }));
	CHECK(run(client, "project.preview").at("playing") == true);
	CHECK(run(client, "project.preview").at("file") == utf8(file));
	run(client, "audio.render", {{"frames", previewFrames}});
	CHECK(capture(0, previewFrames, previewFrames) == mainLeft);
	CHECK(capture(1, previewFrames, previewFrames) == mainRight); // It stops at its end.
	CHECK(waitForEvent(client, "project.previewChanged", [](const Json& data) { return data.at("playing") == false; }));
	CHECK(run(client, "project.preview").at("playing") == false);

	// Stopping it earlier leaves silence.
	run(client, "project.playPreview", {{"file", utf8(file)}});
	run(client, "audio.render", {{"frames", 4800}});
	run(client, "project.stopPreview");
	CHECK(waitForEvent(client, "project.previewChanged", [](const Json& data) { return data.at("playing") == false; }));
	run(client, "audio.render", {{"frames", 4800}});
	CHECK(capture(0, (2 * previewFrames) + 4800, 4800) == std::vector<float>(4800, 0.0f));

	// A file without a preview can't play, and Remove takes the open project's away from the file on the next save.
	run(client, "project.new");
	run(client, "track.add", {{"type", "audio"}});
	const fs::path other = dir.path() / "Other.dawproject";
	run(client, "project.save", {{"path", utf8(other)}});
	CHECK(run(client, "project.recent").at("projects").at(0).at("preview") == false);
	CHECK_THAT(reject(client, "project.playPreview", {{"file", utf8(other)}}), ContainsSubstring("no preview"));
	CHECK_THAT(reject(client, "project.removePreview"), ContainsSubstring("no preview"));

	run(client, "project.load", {{"path", utf8(file)}});
	CHECK(run(client, "project.preview").at("available") == true);
	CHECK(run(client, "project.removePreview") == Json{{"available", false}, {"playing", false}, {"file", nullptr}});
	CHECK(modified(client));
	run(client, "project.save");
	CHECK(run(client, "project.recent").at("projects").at(0).at("preview") == false);
}

TEST_CASE("a project preview comes from a middle section of the project", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 30}});
	constexpr size_t projectFrames = size_t{8} * 48000;
	constexpr size_t previewFrames = size_t{5} * 48000;
	const auto ramp = [](size_t frame) { return static_cast<float>(frame + 1) / 65536.0f; };
	test::Audio audio;
	audio.channels = 2;
	audio.sampleRate = 48000;
	for (size_t frame = 0; frame < projectFrames; ++frame)
	{
		audio.samples.push_back(ramp(frame));
		audio.samples.push_back(ramp(frame));
	}
	test::writeWav(dir.path() / "ramp.wav", audio);
	const ObjectId media =
		run(client, "media.add", {{"path", utf8(dir.path() / "ramp.wav")}}).at("media").at("id").get<ObjectId>();
	const ObjectId clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	const ObjectId track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}})
							   .at("track")
							   .at("id")
							   .get<ObjectId>();
	run(client, "audioEvent.add",
		{{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0},
			{"length", static_cast<int64_t>(projectFrames)}});
	run(client, "project.createPreview");
	// 5 of the project's 8 seconds, from the middle: from 1.5 to 6.5 seconds.
	const auto capture = [&client](size_t start, size_t frames)
	{
		return run(client, "audio.capture", {{"channel", 0}, {"start", start}, {"frames", frames}})
			.at("samples")
			.get<std::vector<float>>();
	};
	CHECK_THAT(capture(0, 1)[0], Catch::Matchers::WithinAbs(ramp(72000), 1e-6));
	CHECK_THAT(capture(previewFrames - 1, 1)[0],
		Catch::Matchers::WithinAbs(ramp(((projectFrames + previewFrames) / 2) - 1), 1e-6));
}

TEST_CASE("a project preview starts at the preview start, which the project keeps", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 30}});
	constexpr size_t projectFrames = size_t{8} * 48000;
	const auto ramp = [](size_t frame) { return static_cast<float>(frame + 1) / 65536.0f; };
	test::Audio audio;
	audio.channels = 2;
	audio.sampleRate = 48000;
	for (size_t frame = 0; frame < projectFrames; ++frame)
	{
		audio.samples.push_back(ramp(frame));
		audio.samples.push_back(ramp(frame));
	}
	test::writeWav(dir.path() / "ramp.wav", audio);
	const ObjectId media =
		run(client, "media.add", {{"path", utf8(dir.path() / "ramp.wav")}}).at("media").at("id").get<ObjectId>();
	const ObjectId clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	const ObjectId track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}})
							   .at("track")
							   .at("id")
							   .get<ObjectId>();
	run(client, "audioEvent.add",
		{{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0},
			{"length", static_cast<int64_t>(projectFrames)}});
	const fs::path file = dir.path() / "Song.dawproject";
	run(client, "project.save", {{"path", utf8(file)}});
	REQUIRE(!modified(client));
	constexpr size_t previewFrames = size_t{5} * 48000;
	const auto sampleAt = [&client](size_t start)
	{
		return run(client, "audio.capture", {{"channel", 0}, {"start", start}, {"frames", 1}})
			.at("samples")
			.at(0)
			.get<float>();
	};
	CHECK(run(client, "project.preview").at("start") == nullptr);

	// Set Preview Start to Cursor sets it to the project cursor, which counts as a change of the project.
	run(client, "transport.locate", {{"position", 96000}});
	CHECK(run(client, "project.setPreviewStart") == Json{{"start", 96000}});
	CHECK(modified(client));
	CHECK(run(client, "project.preview").at("start") == 96000);

	// The preview's 5 seconds come from the preview start instead of from a middle section.
	run(client, "project.createPreview");
	CHECK_THAT(sampleAt(0), Catch::Matchers::WithinAbs(ramp(96000), 1e-6));

	// The start is saved with the project file.
	run(client, "project.save");
	run(client, "project.new");
	CHECK(run(client, "project.preview").at("start") == nullptr);
	run(client, "project.load", {{"path", utf8(file)}});
	CHECK(run(client, "project.preview").at("start") == 96000);
	run(client, "project.createPreview");
	CHECK_THAT(sampleAt(previewFrames), Catch::Matchers::WithinAbs(ramp(96000), 1e-6));

	// A position sets it directly, for MCP and Lua.
	CHECK(run(client, "project.setPreviewStart", {{"position", 144000}}) == Json{{"start", 144000}});
	run(client, "project.createPreview");
	CHECK_THAT(sampleAt(2 * previewFrames), Catch::Matchers::WithinAbs(ramp(144000), 1e-6));
}

TEST_CASE("a project preview is refused while recording and leaves the take running", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 30}});
	constexpr size_t frames = size_t{1} * 48000;
	test::Audio audio;
	audio.channels = 2;
	audio.sampleRate = 48000;
	audio.samples.assign(frames * 2, 0.5f);
	test::writeWav(dir.path() / "tone.wav", audio);
	const ObjectId media =
		run(client, "media.add", {{"path", utf8(dir.path() / "tone.wav")}}).at("media").at("id").get<ObjectId>();
	const ObjectId clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	const ObjectId track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}})
							   .at("track")
							   .at("id")
							   .get<ObjectId>();
	run(client, "audioEvent.add",
		{{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", static_cast<int64_t>(frames)}});

	run(client, "transport.record");
	REQUIRE(run(client, "transport.get").at("recording") == true);
	CHECK_THAT(reject(client, "project.createPreview"), ContainsSubstring("stop recording first"));
	// The take goes on: the transport still records and keeps moving.
	const int64_t before = run(client, "transport.get").at("position").get<int64_t>();
	run(client, "audio.render", {{"frames", 4800}});
	const Json after = run(client, "transport.get");
	CHECK(after.at("recording") == true);
	CHECK(after.at("position").get<int64_t>() > before);
	run(client, "transport.stop");
}

TEST_CASE(
	"project.inLocations lists the projects in the hub's user locations and their project folders", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	CHECK(run(client, "project.inLocations").at("projects").empty());

	const fs::path first = dir.path() / "Sessions";
	const fs::path second = dir.path() / "Archive";
	fs::create_directories(first / "Song" / "Deeper");
	fs::create_directories(second);
	for (const fs::path& file : {first / "Loose.dawproject", first / "Song" / "Song.dawproject",
			 first / "Song" / "notes.txt", first / "Song" / "Deeper" / "Lost.dawproject", second / "Old.dawproject"})
		std::ofstream(file) << "x";
	// The setting's order, then by file in each; a location that isn't there has none, and deeper folders aren't
	// project folders.
	run(client, "settings.set",
		{{"key", "hub.userLocations"}, {"value", Json::array({utf8(second), utf8(dir.path() / "Gone"), utf8(first)})}});
	Json projects = run(client, "project.inLocations").at("projects");
	REQUIRE(projects.size() == 3);
	for (Json& project : projects)
		project.erase("modified"); // checked with the templates' (when their files were written)
	CHECK(projects[0] == Json{{"file", utf8(second / "Old.dawproject")}, {"name", "Old"}, {"location", utf8(second)}});
	CHECK(projects[1].at("file") == utf8(first / "Loose.dawproject"));
	CHECK(projects[2] ==
		Json{{"file", utf8(first / "Song" / "Song.dawproject")}, {"name", "Song"}, {"location", utf8(first)}});
}

TEST_CASE("project files are renamed and deleted, and the recent projects follow, but not the open project's",
	"[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const fs::path song = dir.path() / "Song.dawproject";
	const fs::path other = dir.path() / "Other.dawproject";
	run(client, "project.save", {{"path", utf8(other)}});
	run(client, "project.save", {{"path", utf8(song)}});
	CHECK_THAT(reject(client, "project.renameFile", {{"file", utf8(song)}, {"name", "Tune"}}),
		ContainsSubstring("another name"));
	CHECK_THAT(reject(client, "project.deleteFile", {{"file", utf8(song)}}), ContainsSubstring("close it"));
	run(client, "project.new");

	// Renamed in its folder, under a file name that no other file there has; the recent project follows.
	CHECK_THAT(
		reject(client, "project.renameFile", {{"file", utf8(song)}, {"name", "Other"}}), ContainsSubstring("already"));
	CHECK_THAT(
		reject(client, "project.renameFile", {{"file", utf8(song)}, {"name", "a/b"}}), ContainsSubstring("name"));
	const fs::path tune = dir.path() / "Tune.dawproject";
	CHECK(run(client, "project.renameFile", {{"file", utf8(song)}, {"name", "Tune"}}).at("file") == utf8(tune));
	CHECK(fs::is_regular_file(tune));
	CHECK(!fs::exists(song));
	CHECK(recent(client) == std::vector<std::string>{utf8(tune), utf8(other)});

	// A name that differs only in case is the same file, also where the file system folds case.
	const fs::path upper = dir.path() / "TUNE.dawproject";
	CHECK(run(client, "project.renameFile", {{"file", utf8(tune)}, {"name", "TUNE"}}).at("file") == utf8(upper));
	CHECK(fs::is_regular_file(upper));
	CHECK(recent(client) == std::vector<std::string>{utf8(upper), utf8(other)});

	// Deleted, and out of the recent projects; only project files.
	std::ofstream(dir.path() / "notes.txt") << "x";
	CHECK_THAT(reject(client, "project.deleteFile", {{"file", utf8(dir.path() / "notes.txt")}}),
		ContainsSubstring("no project file"));
	run(client, "project.deleteFile", {{"file", utf8(upper)}});
	CHECK(!fs::exists(upper));
	CHECK(recent(client) == std::vector<std::string>{utf8(other)});
}

TEST_CASE("save and load succeed when the recent projects can't be written", "[integration]")
{
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	// A folder in the place of the recent projects' file: it can't be read, kept as a backup or replaced.
	fs::create_directories(dir.path() / "settings" / "recent-projects.json");
	std::mutex mutex;
	std::vector<std::string> events;
	const Listener listener(engine,
		[&](const Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "project.saved" || event.name == "project.reset")
				events.push_back(event.name);
		});

	run(client, "project.save", {{"path", utf8(file)}});
	CHECK(fs::is_regular_file(file));
	CHECK(!modified(client));
	run(client, "track.add", {{"type", "audio"}});
	run(client, "project.load", {{"path", utf8(file)}});
	CHECK(trackCount(client) == 0);
	CHECK(recent(client).empty()); // the list couldn't be written
	const std::scoped_lock lock(mutex);
	CHECK(events == std::vector<std::string>{"project.saved", "project.reset"});
}

TEST_CASE("templates are projects in the settings folder that new projects start from", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	CHECK(run(client, "project.templates").at("templates").empty());

	run(client, "project.set", {{"sampleRate", 44100.0}});
	run(client, "track.add", {{"type", "instrument"}});
	run(client, "track.add", {{"type", "audio"}});
	const Json saved = run(client, "project.saveTemplate", {{"name", "Band"}});
	CHECK(saved.at("file") == utf8(dir.path() / "settings" / "Project Templates" / "Band.dawproject"));
	CHECK(modified(client)); // saving a template doesn't save the project
	CHECK(run(client, "project.location").at("file").is_null());
	CHECK_THAT(reject(client, "project.saveTemplate", {{"name", "a/b"}}), ContainsSubstring("name"));
	// Nor names that Windows keeps for devices, which before Windows 11 are devices with an extension too, or names
	// that end in a dot or a space, which Windows drops.
	for (const char* name : {"NUL", "con", "Com1", "LPT9.mix", "aux .x", "Band.", "Band "})
	{
		INFO(name);
		CHECK_THAT(reject(client, "project.saveTemplate", {{"name", name}}), ContainsSubstring("name"));
	}

	const Json templates = run(client, "project.templates").at("templates");
	REQUIRE(templates.size() == 1);
	CHECK(templates[0].at("name") == "Band");
	CHECK(templates[0].at("file") == saved.at("file"));

	run(client, "project.new");
	CHECK(trackCount(client) == 0);
	run(client, "project.new", {{"template", "Band"}});
	const Json project = run(client, "project.get");
	CHECK(project.at("tracks").size() == 2);
	CHECK(project.at("sampleRate") == 44100.0);
	CHECK(run(client, "project.location").at("file").is_null()); // untitled: saving asks where
	CHECK(!modified(client));
	CHECK(run(client, "history.get").at("steps").empty());
	CHECK_THAT(reject(client, "project.new", {{"template", "Nothing"}}), ContainsSubstring("Nothing"));
	// Only templates in Project Templates: a name that isn't a file name is refused.
	fs::copy_file(fs::u8path(saved.at("file").get<std::string>()), dir.path() / "settings" / "x.dawproject");
	CHECK_THAT(reject(client, "project.new", {{"template", "../x"}}), ContainsSubstring("name"));
	// A template named as a device on Windows, which earlier builds saved and Linux, macOS and Windows 11 keep as a
	// file, still opens, although no template can be saved under such a name any more.
	const fs::path device = dir.path() / "settings" / "Project Templates" / "Aux.dawproject";
	if (canBeFile(device))
	{
		fs::copy_file(fs::u8path(saved.at("file").get<std::string>()), device);
		run(client, "project.new", {{"template", "Aux"}});
		CHECK(trackCount(client) == 2);
	}
	else
	{
		WARN("Aux.dawproject is a device here, as on Windows 10: the template of that name isn't checked.");
	}
}

TEST_CASE("templates are renamed and deleted by name", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const fs::path folder = dir.path() / "settings" / "Project Templates";
	run(client, "track.add", {{"type", "audio"}});
	run(client, "project.saveTemplate", {{"name", "Band"}});
	run(client, "project.saveTemplate", {{"name", "Duo"}});

	const Json renamed = run(client, "project.renameTemplate", {{"name", "Band"}, {"newName", "Big Band"}});
	CHECK(renamed.at("file") == utf8(folder / "Big Band.dawproject"));
	CHECK(!fs::exists(folder / "Band.dawproject"));
	run(client, "project.new", {{"template", "Big Band"}});
	CHECK(trackCount(client) == 1);
	// Only in case, which the file systems of Windows and macOS don't tell apart.
	run(client, "project.renameTemplate", {{"name", "Duo"}, {"newName", "DUO"}});
	const Json templates = run(client, "project.templates").at("templates");
	REQUIRE(templates.size() == 2);
	CHECK(templates[1].at("name") == "DUO");

	CHECK_THAT(reject(client, "project.renameTemplate", {{"name", "Big Band"}, {"newName", "DUO"}}),
		ContainsSubstring("already"));
	CHECK_THAT(reject(client, "project.renameTemplate", {{"name", "Nothing"}, {"newName", "Other"}}),
		ContainsSubstring("Nothing"));
	CHECK_THAT(
		reject(client, "project.renameTemplate", {{"name", "DUO"}, {"newName", "a/b"}}), ContainsSubstring("name"));
	CHECK_THAT(
		reject(client, "project.renameTemplate", {{"name", "../x"}, {"newName", "x"}}), ContainsSubstring("name"));

	CHECK(run(client, "project.deleteTemplate", {{"name", "DUO"}}).at("file") == utf8(folder / "DUO.dawproject"));
	CHECK(!fs::exists(folder / "DUO.dawproject"));
	CHECK(run(client, "project.templates").at("templates").size() == 1);
	CHECK_THAT(reject(client, "project.deleteTemplate", {{"name", "DUO"}}), ContainsSubstring("DUO"));
	CHECK_THAT(reject(client, "project.deleteTemplate", {{"name", "../x"}}), ContainsSubstring("name"));
}

TEST_CASE("project.templates lists the templates by name, and hub.projectsPageOrder orders the Projects page's lists",
	"[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	for (const char* name : {"Trio", "Band", "Solo", "Duo"})
		run(client, "project.saveTemplate", {{"name", name}});
	const auto names = [&client]
	{
		std::vector<std::string> found;
		const Json templates = run(client, "project.templates").at("templates");
		for (const Json& item : templates)
			found.push_back(item.at("name").get<std::string>());
		return found;
	};

	// By name; the Hub Settings' Move Up and Move Down reorder the lists of the Projects page themselves, not the
	// templates in the list (reference manual pp. 124-125): that order is the user setting hub.projectsPageOrder,
	// which holds the lists' keys, "templates", "recent" and each user location's path.
	CHECK(names() == std::vector<std::string>{"Band", "Duo", "Solo", "Trio"});
	CHECK(run(client, "settings.get", {{"key", "hub.projectsPageOrder"}}).at("value") ==
		Json::array({"templates", "recent"}));
	run(client, "settings.set",
		{{"key", "hub.projectsPageOrder"},
			{"value", Json::array({"recent", "templates", utf8(dir.path() / "Sessions")})}});
	CHECK(run(client, "settings.get", {{"key", "hub.projectsPageOrder"}}).at("value") ==
		Json::array({"recent", "templates", utf8(dir.path() / "Sessions")}));
	CHECK_THAT(reject(client, "settings.set", {{"key", "hub.projectsPageOrder"}, {"value", Json::array({1})}}),
		ContainsSubstring("hub.projectsPageOrder"));
}

TEST_CASE("templates keep a description and a category, and the hub's lists say when their files were written",
	"[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const fs::path folder = dir.path() / "settings" / "Project Templates";

	// Save as Template's Content Summary and Template Category (reference manual p. 127), which a rename keeps.
	run(client, "project.saveTemplate",
		{{"name", "Band"}, {"description", "Drums, bass and two guitars"}, {"category", "recording"}});
	run(client, "project.saveTemplate", {{"name", "Plain"}});
	CHECK_THAT(reject(client, "project.saveTemplate", {{"name", "Jazz"}, {"category", "jazz"}}),
		ContainsSubstring("category"));
	run(client, "project.renameTemplate", {{"name", "Band"}, {"newName", "Big Band"}});
	Json templates = run(client, "project.templates").at("templates");
	REQUIRE(templates.size() == 2);
	CHECK(templates[0].at("description") == "Drums, bass and two guitars");
	CHECK(templates[0].at("category") == "recording");
	CHECK(templates[1].at("description") == "");
	CHECK(templates[1].at("category") == "");
	// The template loads as before.
	run(client, "project.new", {{"template", "Big Band"}});

	// modified: when the file was written, in seconds since 1970, which the Sorting Options sort by.
	const fs::path plain = folder / "Plain.dawproject";
	fs::last_write_time(plain, fs::last_write_time(plain) - std::chrono::hours(24));
	templates = run(client, "project.templates").at("templates");
	const std::int64_t band = templates[0].at("modified").get<std::int64_t>();
	CHECK(std::abs(band - static_cast<std::int64_t>(std::time(nullptr))) < 3600);
	CHECK(std::abs(band - templates[1].at("modified").get<std::int64_t>() - 86400) < 60);

	const fs::path sessions = dir.path() / "Sessions";
	fs::create_directories(sessions);
	run(client, "project.save", {{"path", utf8(sessions / "Song.dawproject")}});
	run(client, "settings.set", {{"key", "hub.userLocations"}, {"value", Json::array({utf8(sessions)})}});
	CHECK(std::abs(run(client, "project.inLocations").at("projects").at(0).at("modified").get<std::int64_t>() - band) <
		3600);

	// The Sorting Options and the template filter are user settings.
	run(client, "settings.set", {{"key", "hub.sorting"}, {"value", {{"templates", "date"}, {utf8(sessions), "name"}}}});
	run(client, "settings.set", {{"key", "hub.templateCategory"}, {"value", "recording"}});
	CHECK_THAT(reject(client, "settings.set", {{"key", "hub.sorting"}, {"value", {{"recent", "size"}}}}),
		ContainsSubstring("hub.sorting"));
	CHECK_THAT(reject(client, "settings.set", {{"key", "hub.templateCategory"}, {"value", "jazz"}}),
		ContainsSubstring("hub.templateCategory"));
}

TEST_CASE("without a settings folder there are no templates, recent projects or untitled auto saves", "[integration]")
{
	Engine engine;
	Client client(engine);
	CHECK(run(client, "project.templates").at("templates").empty());
	CHECK_THAT(reject(client, "project.saveTemplate", {{"name", "Band"}}), ContainsSubstring("settings folder"));
	CHECK(recent(client).empty());
	run(client, "track.add", {{"type", "audio"}});
	CHECK(run(client, "project.autoSave").at("file").is_null());
}

// The File menu and the start screen in the app's UI (ui/projectfiles.h), driven with ui::Automation as MCP's UI tools
// do; file dialogs are answered as the user would (Shell::answerFileDialog, MCP's ui_file_dialog).
namespace
{
	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	bool shown(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		return found.size() == 1 && found[0].at("visible").get<bool>();
	}

	bool disabled(test::UiApp& app, const std::string& selector)
	{
		const Json found = elements(app, selector);
		REQUIRE(found.size() == 1);
		return found[0].value("attributes", Json::object()).contains("disabled");
	}

	void click(test::UiApp& app, const std::string& selector, int count = 1)
	{
		INFO("click " << selector);
		REQUIRE(app.waitUntil([&app, &selector] { return shown(app, selector); }));
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, gnubase::ui::MouseButton::Left, count, {});
		app.shell().step(std::chrono::milliseconds(0));
	}

	// Chooses the value in the first drop-down list that the selector matches in the main window, as the user does.
	void choose(test::UiApp& app, const std::string& selector, const std::string& value)
	{
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (auto* select =
					dynamic_cast<Rml::ElementFormControlSelect*>(context.GetDocument(i)->QuerySelector(selector)))
			{
				select->SetValue(value);
				app.shell().step(std::chrono::milliseconds(0));
				return;
			}
		FAIL("there is no " + selector);
	}

	// File > item.
	void fileMenu(test::UiApp& app, const std::string& command)
	{
		click(app, "#menu-bar button[menu=file-menu]");
		click(app, "menuitem[command=\"" + command + "\"]");
	}

	// Waits for the file dialog that the UI shows and answers it with the files.
	gnubase::ui::FileDialog answer(test::UiApp& app, std::vector<fs::path> files)
	{
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		const auto [id, dialog] = *app.shell().fileDialogs().begin();
		const bool answered = app.shell().answerFileDialog(id, std::move(files));
		CHECK(answered);
		return dialog;
	}

	Json location(test::UiApp& app)
	{
		return app.call("project.location").at("file");
	}

	// The unsaved changes question in the main window, or null.
	Rml::Element* question(test::UiApp& app)
	{
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (Rml::Element* dialog = context.GetDocument(i)->GetElementById("discard-changes-dialog"))
				return dialog;
		return nullptr;
	}

	// Whether SDL's window is minimized.
	bool minimizedWindow(gnubase::ui::WindowId id)
	{
		SDL_Window* window = SDL_GetWindowFromID(static_cast<SDL_WindowID>(id));
		return window != nullptr && (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0;
	}

	// Minimizes the window and steps until SDL says so. False, with a warning, where SDL's video driver can't minimize
	// a window, as the offscreen driver the tests use on Linux can't.
	bool minimizeWindow(test::UiApp& app, gnubase::ui::WindowId id)
	{
		SDL_Window* window = SDL_GetWindowFromID(static_cast<SDL_WindowID>(id));
		REQUIRE(window != nullptr);
		if (!SDL_MinimizeWindow(window))
		{
			WARN("SDL's video driver cannot minimize a window (" << SDL_GetError()
																 << "): the window isn't checked for being restored.");
			return false;
		}
		REQUIRE(app.waitUntil([id] { return minimizedWindow(id); }));
		return true;
	}

	// What SDL sends when the user closes the last visible window (SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE): the window's
	// close request, and then its own quit request, which GNUbase handles in the same step.
	void closeLastWindow(test::UiApp& app)
	{
		SDL_Event close{};
		close.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
		close.window.windowID = app.main().id();
		SDL_Event quit{};
		quit.type = SDL_EVENT_QUIT;
		REQUIRE(SDL_PushEvent(&close));
		REQUIRE(SDL_PushEvent(&quit));
	}
}

TEST_CASE("File > Save As, Save and Save New Version save the project through file dialogs", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	app.call("track.add", {{"type", "audio"}});

	// Save on a project without a file asks where, as Save As does; the extension is added.
	fileMenu(app, "file.save");
	const gnubase::ui::FileDialog dialog = answer(app, {dir.path() / "Song"});
	CHECK(dialog.kind == gnubase::ui::FileDialogKind::Save);
	CHECK(dialog.filters.at(0).extensions == "dawproject");
	const std::string song = utf8(fs::absolute(dir.path() / "Song.dawproject"));
	REQUIRE(app.waitUntil([&app, &song] { return location(app) == song; }));

	app.call("track.add", {{"type", "audio"}});
	fileMenu(app, "file.save"); // to its file, without asking
	REQUIRE(app.waitUntil([&app] { return !app.call("project.revision").at("modified").get<bool>(); }));
	CHECK(app.shell().fileDialogs().empty());

	fileMenu(app, "file.saveNewVersion");
	const std::string version = utf8(fs::absolute(dir.path() / "Song-01.dawproject"));
	REQUIRE(app.waitUntil([&app, &version] { return location(app) == version; }));

	fileMenu(app, "file.saveAs");
	answer(app, {dir.path() / "Other.dawproject"});
	REQUIRE(app.waitUntil([&app] { return location(app).get<std::string>().find("Other") != std::string::npos; }));
	fileMenu(app, "file.saveAs");
	answer(app, {}); // cancelled: nothing happens
	CHECK(location(app).get<std::string>().find("Other") != std::string::npos);

	// A name with a dot isn't taken for one with an extension.
	fileMenu(app, "file.saveAs");
	answer(app, {dir.path() / "Song v1.2"});
	const std::string dotted = utf8(fs::absolute(dir.path() / "Song v1.2.dawproject"));
	REQUIRE(app.waitUntil([&app, &dotted] { return location(app) == dotted; }));
	fileMenu(app, "file.saveNewVersion"); // numbered from the whole name
	const std::string dottedVersion = utf8(fs::absolute(dir.path() / "Song v1.2-01.dawproject"));
	REQUIRE(app.waitUntil([&app, &dottedVersion] { return location(app) == dottedVersion; }));

	// The extension in another case is the extension.
	fileMenu(app, "file.saveAs");
	answer(app, {dir.path() / "Mix.DAWPROJECT"});
	const std::string upper = utf8(fs::absolute(dir.path() / "Mix.DAWPROJECT"));
	REQUIRE(app.waitUntil([&app, &upper] { return location(app) == upper; }));
	fileMenu(app, "file.saveNewVersion");
	const std::string upperVersion = utf8(fs::absolute(dir.path() / "Mix-01.dawproject"));
	REQUIRE(app.waitUntil([&app, &upperVersion] { return location(app) == upperVersion; }));

	// A name that ends in a dot, as the dialogs of Linux return it as typed, is saved without a second dot.
	fileMenu(app, "file.saveAs");
	answer(app, {dir.path() / "Take."});
	const std::string take = utf8(fs::absolute(dir.path() / "Take.dawproject"));
	REQUIRE(app.waitUntil([&app, &take] { return location(app) == take; }));

	// Dots and spaces at the end go before the extension is checked, which Windows drops anyway, so that a name ending
	// in the extension and then a dot or a space gets it once (#706).
	// A name of only dots and spaces is Untitled.
	const std::vector<std::pair<std::string, std::string>> typed{{"Final.dawproject.", "Final.dawproject"},
		{"Live.DAWPROJECT ", "Live.DAWPROJECT"}, {"Demo . .", "Demo.dawproject"}, {". .", "Untitled.dawproject"}};
	for (const auto& [name, saved] : typed)
	{
		INFO(name);
		fileMenu(app, "file.saveAs");
		answer(app, {dir.path() / fs::u8path(name)});
		const std::string expected = utf8(fs::absolute(dir.path() / fs::u8path(saved)));
		REQUIRE(app.waitUntil([&app, &expected] { return location(app) == expected; }));
		CHECK(fs::is_regular_file(dir.path() / fs::u8path(saved)));
	}
	CHECK(!fs::exists(dir.path() / "Final.dawproject.dawproject"));

	// A file that the name becomes and the dialog didn't name, which the dialog didn't ask about, as the dialogs of
	// Linux check the name as typed: GNUbase asks before it replaces it (#798). Cancel keeps it.
	const std::string untitled = utf8(fs::absolute(dir.path() / "Untitled.dawproject"));
	const std::string final = utf8(fs::absolute(dir.path() / "Final.dawproject"));
	const auto finalSaved = fs::last_write_time(dir.path() / "Final.dawproject");
	fileMenu(app, "file.saveAs");
	answer(app, {dir.path() / "Final.dawproject."});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#replace-file-dialog"); }));
	CHECK_THAT(
		elements(app, "#replace-file-message")[0].at("text").get<std::string>(), ContainsSubstring("Final.dawproject"));
	click(app, "#replace-file-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#replace-file-dialog"); }));
	CHECK(location(app) == untitled);
	// Compared into a bool: Catch2 can't print a file time where libc++ counts it in __int128 (macOS).
	const bool finalKept = fs::last_write_time(dir.path() / "Final.dawproject") == finalSaved;
	CHECK(finalKept);
	// Replace saves, also for a name without the extension.
	for (const char* name : {"Final.", "Final"})
	{
		INFO(name);
		fileMenu(app, "file.saveAs");
		answer(app, {dir.path() / name});
		click(app, "#replace-file");
		REQUIRE(app.waitUntil([&app, &final] { return location(app) == final; }));
		app.call("project.save", {{"path", untitled}});
	}
	// The file the dialog named is the dialog's to ask about.
	fileMenu(app, "file.saveAs");
	answer(app, {dir.path() / "Final.dawproject"});
	REQUIRE(app.waitUntil([&app, &final] { return location(app) == final; }));
	CHECK(elements(app, "#replace-file-dialog").empty());

	// A name that Windows keeps for a device is the user's to choose: with the extension it is a file like any other on
	// Linux, macOS and Windows 11. On Windows 10 it is still the device.
	if (!canBeFile(dir.path() / "NUL.dawproject"))
	{
		WARN("NUL.dawproject is a device here, as on Windows 10: Save As of a device name isn't checked.");
		return;
	}
	fileMenu(app, "file.saveAs");
	answer(app, {dir.path() / "NUL"});
	const std::string device = utf8(fs::absolute(dir.path() / "NUL.dawproject"));
	REQUIRE(app.waitUntil([&app, &device] { return location(app) == device; }));
	CHECK(fs::is_regular_file(dir.path() / "NUL.dawproject"));
}

TEST_CASE("Save, Save As and Save New Version refer to the media, or copy them into the file with a setting", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	test::writeWav(dir.path() / "take.wav", {std::vector<float>(480, 0.5F), 1, 48000});
	app.call("media.add", {{"path", utf8(dir.path() / "take.wav")}});
	const auto saved = [&app](const char* command, const fs::path& file)
	{
		fileMenu(app, command);
		const std::string path = utf8(fs::absolute(file));
		REQUIRE(app.waitUntil([&app, &path]
			{ return location(app) == path && !app.call("project.revision").at("modified").get<bool>(); }));
		return dawProjectEmbedsMedia(path);
	};
	fileMenu(app, "file.saveAs");
	answer(app, {dir.path() / "Song.dawproject"});
	REQUIRE(app.waitUntil([&app] { return location(app).is_string(); }));
	CHECK(!dawProjectEmbedsMedia(utf8(dir.path() / "Song.dawproject")));
	CHECK(!saved("file.saveNewVersion", dir.path() / "Song-01.dawproject"));
	app.call("track.add", {{"type", "audio"}});
	CHECK(!saved("file.save", dir.path() / "Song-01.dawproject"));

	app.call("settings.set", {{"key", "project.embedMedia"}, {"value", true}});
	CHECK(saved("file.saveNewVersion", dir.path() / "Song-02.dawproject"));
	app.call("track.add", {{"type", "audio"}});
	CHECK(saved("file.save", dir.path() / "Song-02.dawproject"));
	fileMenu(app, "file.saveAs");
	answer(app, {dir.path() / "Whole.dawproject"});
	REQUIRE(app.waitUntil(
		[&app, whole = utf8(fs::absolute(dir.path() / "Whole.dawproject"))] { return location(app) == whole; }));
	CHECK(dawProjectEmbedsMedia(utf8(dir.path() / "Whole.dawproject")));
}

TEST_CASE("the windows' titles show the project's name and whether it has unsaved changes", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const auto titles = [&app](const std::string& title)
	{
		return app.waitUntil(
			[&app, &title]
			{
				const Json windows = app.ui().windows();
				const Json& open = windows.at("windows");
				return std::all_of(open.begin(), open.end(),
					[&title](const Json& window)
					{
						return window.at("title") ==
							(window.at("main").get<bool>() ? title + " - Kuhbeat" : "Mixer - " + title);
					});
			});
	};
	CHECK(titles("Untitled"));
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return app.shell().windows().size() == 2; }));
	CHECK(titles("Untitled"));
	app.call("track.add", {{"type", "audio"}});
	CHECK(titles("Untitled*"));
	app.call("project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	CHECK(titles("Song"));
	app.call("track.add", {{"type", "audio"}});
	CHECK(titles("Song*"));
	app.call("project.save");
	CHECK(titles("Song"));
	app.call("history.undo");
	CHECK(titles("Song*"));
	app.call("project.saveNewVersion");
	CHECK(titles("Song-01"));
	app.call("track.add", {{"type", "audio"}});
	app.call("project.revert");
	CHECK(titles("Song-01"));
	app.call("project.save", {{"path", utf8(dir.path() / "Other.dawproject")}});
	CHECK(titles("Other"));
	app.call("project.load", {{"path", utf8(dir.path() / "Song.dawproject")}});
	CHECK(titles("Song"));
	app.call("project.close");
	CHECK(titles("Untitled"));
}

TEST_CASE("a project file dropped on the main window opens, asking about unsaved changes first", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	app.call("track.add", {{"type", "audio"}});
	const std::string song = utf8(fs::absolute(dir.path() / "Song.DAWproject"));
	app.call("project.save", {{"path", song}});
	test::writeWav(dir.path() / "take.wav", {std::vector<float>(480, 0.5F), 1, 48000});
	const auto drop = [&](const char* selector)
	{ app.ui().drop(std::nullopt, {selector, 0, std::nullopt}, {dir.path() / "take.wav", fs::u8path(song)}); };

	app.call("project.new");
	drop("event-lanes.events");
	REQUIRE(app.waitUntil([&] { return location(app) == song; }));
	CHECK(app.call("project.get").at("tracks").size() == 1);
	CHECK(app.call("project.get").at("media").empty()); // the other file isn't imported
	CHECK(elements(app, "#import-options-dialog").empty());

	app.call("project.new");
	app.call("track.add", {{"type", "midi"}});
	app.call("track.add", {{"type", "midi"}});
	drop("#track-list");
	REQUIRE(app.waitUntil([&app] { return question(app) != nullptr; }));
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return question(app) == nullptr; }));
	CHECK(app.call("project.get").at("tracks").size() == 2);
	drop("#menu-bar"); // anywhere in the window
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&] { return location(app) == song; }));

	// Also on the start screen, which closes.
	app.call("project.new");
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	drop("#start-screen");
	REQUIRE(app.waitUntil([&] { return location(app) == song && !shown(app, "#start-screen"); }));
}

TEST_CASE("a save that refers to missing media files instead of having them in it says so", "[ui]")
{
	// #1614: the file keeps no copy of a file that is gone, which the user learns.
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("settings.set", {{"key", "project.embedMedia"}, {"value", true}});
	const test::TempDir dir;
	const fs::path gone = dir.path() / "gone.wav";
	app.call("media.add", {{"path", utf8(gone)}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 10}});
	app.call("project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	const std::string command = GENERATE("file.save", "file.saveAs", "file.saveNewVersion");
	fileMenu(app, command);
	if (command == "file.saveAs")
		answer(app, {dir.path() / "Song.dawproject"});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	const std::string message = elements(app, "#project-error-message").at(0).at("text").get<std::string>();
	CHECK_THAT(message, ContainsSubstring("gone.wav"));
	CHECK_THAT(message, ContainsSubstring("media and freeze files"));
	CHECK(fs::is_regular_file(dir.path() / "Song.dawproject"));
	click(app, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-error-dialog"); }));
}

TEST_CASE("the missing media notice takes its text from the string table", "[ui]")
{
	// #52, docs/features/localization.md: the notice names the files that a save left out as user data in a span of
	// its own, while its words come from notices.missingMediaFiles, which a translation and pseudo mode reach.
	test::UiApp app({900, 640}, true);
	app.appUi().showProject();
	app.call("settings.set", {{"key", "project.embedMedia"}, {"value", true}});
	const test::TempDir dir;
	const fs::path gone = dir.path() / "gone.wav";
	app.call("media.add", {{"path", utf8(gone)}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 10}});
	app.call("project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	fileMenu(app, "file.save");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	const Json title = elements(app, "#project-error-title");
	REQUIRE(title.size() == 1);
	INFO(title.dump());
	CHECK(test::translated(title.at(0).value("text", "")));
	// The message is the table's, with the missing file's name as it is in a span of its own.
	const Json message = app.ui().dom(std::nullopt, "#project-error-message", 4).at("elements");
	REQUIRE(message.size() == 1);
	INFO(message.dump());
	std::string plain;
	std::string named;
	for (const Json& child : message.at(0).value("children", Json::array()))
	{
		if (!child.contains("tag"))
		{
			plain += child.value("text", "");
			continue;
		}
		CHECK(child.value("attributes", Json::object()).contains("data-i18n-user"));
		for (const Json& inside : child.value("children", Json::array()))
			named += inside.value("text", "");
	}
	CHECK(test::translated(plain));
	CHECK(named.find("gone.wav") != std::string::npos);
	click(app, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-error-dialog"); }));
}

TEST_CASE("the notice after exporting tracks takes its text from the string table", "[ui]")
{
	// #52, docs/features/localization.md: under the title notices.exportTracks, the notice names the tracks the export
	// left out (notices.exportTracksLeftOut, a form for one track and another for several) and the media files that are
	// missing (notices.missingMediaFiles), their names as user data in spans of their own, while its words come from
	// the table.
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	const test::TempDir dir;
	const std::string gone = utf8(dir.path() / "gone.wav");
	// A folder with a track that can't be exported yet (a VCA track) and an audio track that plays a missing file.
	const ObjectId folder =
		app.call("track.add", {{"type", "folder"}, {"name", "Band"}}).at("track").at("id").get<ObjectId>();
	app.call("track.add", {{"type", "vca"}, {"name", "Faders"}, {"parent", folder}});
	const ObjectId drums = app.call("track.add", {{"type", "audio"}, {"name", "Drums"}, {"parent", folder}})
							   .at("track")
							   .at("id")
							   .get<ObjectId>();
	const Json media =
		app.call("media.add", {{"path", gone}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 10}});
	const Json clip = app.call("clip.add", {{"media", media.at("media").at("id")}});
	app.call("audioEvent.add",
		{{"track", drums}, {"clip", clip.at("clip").at("id")}, {"position", 0}, {"offset", 0}, {"length", 10}});
	const gnubase::ui::StringTable& strings = app.appUi().strings();

	// The notice's words with the names taken out, as the table has them for that many tracks left out. RML drops the
	// whitespace at the end of a text run next to a span, so that the words there have no space before the punctuation
	// that follows a name.
	const auto wordsOf = [&strings](uint64_t tracks)
	{
		std::string words = strings.plural("notices.exportTracksLeftOut", tracks, {{"tracks", ""}}) + " " +
			strings.text("notices.missingMediaFiles", {{"files", ""}});
		for (const std::string& mark : {std::string(" ,"), std::string(" :"), std::string(" .")})
			for (size_t at = words.find(mark); at != std::string::npos; at = words.find(mark))
				words.erase(at, 1);
		return words;
	};
	// The words outside the user data spans, and what those spans hold.
	const auto notice = [&app]()
	{
		const Json message = app.ui().dom(std::nullopt, "#project-error-message", 4).at("elements");
		REQUIRE(message.size() == 1);
		std::string words;
		std::vector<std::string> user;
		for (const Json& child : message.at(0).value("children", Json::array()))
		{
			if (!child.contains("tag"))
			{
				words += child.value("text", "");
				continue;
			}
			CHECK(child.value("attributes", Json::object()).contains("data-i18n-user"));
			std::string held;
			for (const Json& inside : child.value("children", Json::array()))
				held += inside.value("text", "");
			user.push_back(held);
		}
		return std::make_pair(words, user);
	};
	// The track list shows new tracks once their events came: select the folder until it took the selection.
	const auto selectFolder = [&app, folder]
	{
		REQUIRE(app.waitUntil(
			[&app, folder]
			{
				app.appUi().trackList()->select({folder});
				return app.appUi().trackList()->selection() == std::vector<ObjectId>{folder};
			}));
	};
	const auto exportFolder = [&app, &selectFolder, &dir](const char* name)
	{
		selectFolder();
		app.keys().run("file.exportTracks", Json::object(), app.main(), nullptr);
		answer(app, {dir.path() / name});
		REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
		CHECK(test::translated(elements(app, "#project-error-title").at(0).value("text", "")));
	};

	// One track left out: the message for a single track.
	exportFolder("band.dawproject");
	const auto [oneWords, oneUser] = notice();
	INFO(oneWords);
	CHECK(oneWords == wordsOf(1));
	REQUIRE(oneUser.size() == 2);
	CHECK(oneUser[0] == "Faders");
	CHECK_THAT(oneUser[1], ContainsSubstring("gone.wav"));
	click(app, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-error-dialog"); }));

	// Another track left out: the message for several tracks.
	app.call("track.add", {{"type", "vca"}, {"name", "Players"}, {"parent", folder}});
	exportFolder("band-again.dawproject");
	const auto [severalWords, severalUser] = notice();
	INFO(severalWords);
	CHECK(severalWords == wordsOf(2));
	CHECK(oneWords != severalWords);
	REQUIRE(severalUser.size() == 2);
	CHECK(severalUser[0] == "Faders, Players");
	CHECK_THAT(severalUser[1], ContainsSubstring("gone.wav"));
	click(app, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-error-dialog"); }));
}

TEST_CASE("a save or backup that fails shows its error", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path notFolder = dir.path() / "file";
	std::ofstream(notFolder) << "not a folder";

	fileMenu(app, "file.saveAs");
	answer(app, {notFolder / "Song.dawproject"});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK(!elements(app, "#project-error-message").at(0).at("text").get<std::string>().empty());
	click(app, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-error-dialog"); }));
	CHECK(location(app).is_null());

	// A backup fails in its job, after project.backup returned.
	app.call("project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	fileMenu(app, "file.backup");
	answer(app, {notFolder / "Backup"});
	click(app, "#backup-project-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	click(app, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-error-dialog"); }));

	// A backup that is to be opened isn't if the project changed while the job ran, and says so. The job is held at
	// its first progress until the edit ran, so that it can't ask to open the backup first (#1154).
	test::writeWav(dir.path() / "take.wav", {std::vector<float>(96000, 0.25f), 2, 48000}); // 1 s
	app.call("media.add", {{"path", utf8(dir.path() / "take.wav")}});
	app.call("project.save", Json::object());
	const Json song = location(app);
	test::HeldJob held(app.engine(), "project.backup");
	fileMenu(app, "file.backup");
	answer(app, {dir.path() / "Opened"});
	click(app, "#backup-keep-active");
	click(app, "#backup-project-dialog button.primary");
	REQUIRE(app.waitUntil([&held] { return held.held(); }, std::chrono::seconds(30)));
	app.call("project.set", {{"name", "Edited"}});
	CHECK(held.release());
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }, std::chrono::seconds(30)));
	CHECK_THAT(elements(app, "#project-error-message").at(0).at("text").get<std::string>(),
		ContainsSubstring("wasn't opened"));
	CHECK(fs::exists(dir.path() / "Opened" / "Song.dawproject"));
	CHECK(location(app) == song);
	CHECK(app.call("project.get").at("name") == "Edited");
	click(app, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-error-dialog"); }));
}

namespace
{
	// Adds a track and waits until the track list shows it, and a step more: by then the UI handled the engine's
	// events from before, and ran what it posted for them.
	void handleEarlierEvents(test::UiApp& app)
	{
		const size_t tracks = elements(app, "#track-list .track-name").size();
		app.call("track.add", {{"type", "audio"}});
		REQUIRE(
			app.waitUntil([&app, tracks] { return elements(app, "#track-list .track-name").size() == tracks + 1; }));
		app.shell().step(std::chrono::milliseconds(0));
		app.shell().step(std::chrono::milliseconds(0));
	}

	void closeError(test::UiApp& app)
	{
		click(app, "#project-error-dialog button[result=ok]");
		REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-error-dialog"); }));
	}

	// The message of the error dialog that is open.
	std::string errorMessage(test::UiApp& app)
	{
		const Json message = elements(app, "#project-error-message");
		return message.size() == 1 ? message[0].at("text").get<std::string>() : std::string();
	}

	// Closes the main window's document with the element of that id, as its buttons would (ui::closeDialog); false if
	// there is none. For tasks that the shell runs, where a failed REQUIRE would throw through the shell's step.
	bool closeDocumentOf(test::UiApp& app, const std::string& id)
	{
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (const Rml::Element* element = context.GetDocument(i)->GetElementById(id))
				return gnubase::ui::closeDialog(*element->GetOwnerDocument(), "cancel");
		return false;
	}

	// A project whose auto saves fail, as a file is in the place of Auto Saves, with the auto fades dialog open and
	// the error of a failed auto save waiting for it. Returns Auto Saves.
	fs::path errorWaitsForAutoFades(test::UiApp& app, const test::TempDir& dir)
	{
		const fs::path autoSaves = dir.path() / "Auto Saves";
		app.call("project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
		app.call("track.add", {{"type", "audio"}});
		std::ofstream(autoSaves) << "not a folder";
		REQUIRE(app.waitUntil([&app] { return elements(app, "#track-list .track-name").size() == 1; }));
		app.keys().run("project.autoFades", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return shown(app, "#auto-fades"); }));
		app.engine().advanceClock(g_pastInterval);
		handleEarlierEvents(app);
		CHECK(elements(app, "#project-error-dialog").empty());
		return autoSaves;
	}
}

TEST_CASE("an auto save that fails shows its error once, and again when it fails for another reason", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path autoSaves = dir.path() / "Auto Saves";
	app.call("project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	app.call("track.add", {{"type", "audio"}});
	std::ofstream(autoSaves) << "not a folder";

	// The engine's own auto save, once the interval passed.
	app.engine().advanceClock(g_pastInterval);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK_THAT(
		elements(app, "#project-error-message").at(0).at("text").get<std::string>(), ContainsSubstring("auto saved"));
	closeError(app);

	// Not at every interval while it fails for the same reason.
	app.engine().advanceClock(g_pastInterval);
	handleEarlierEvents(app);
	CHECK(!shown(app, "#project-error-dialog"));

	// Another reason: Auto Saves can be made, but a folder is in the place of the auto save's temporary file.
	fs::remove(autoSaves);
	blockSaving(autoSaves / "Song-01.bak");
	app.engine().advanceClock(g_pastInterval);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	closeError(app);
	app.engine().advanceClock(g_pastInterval);
	handleEarlierEvents(app);
	CHECK(!shown(app, "#project-error-dialog"));

	// Again after the project was saved, although the next auto save fails for the same reason.
	fileMenu(app, "file.save");
	REQUIRE(app.waitUntil([&app] { return !app.call("project.revision").at("modified").get<bool>(); }));
	app.call("track.add", {{"type", "audio"}}); // so that the next auto save is due
	app.engine().advanceClock(g_pastInterval);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK_THAT(errorMessage(app), ContainsSubstring("auto saved"));
	closeError(app);
	app.engine().advanceClock(g_pastInterval);
	handleEarlierEvents(app);
	CHECK(!shown(app, "#project-error-dialog"));

	// While another dialog is open the error can't show; it shows at the next failure instead.
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	fs::remove_all(autoSaves);
	std::ofstream(autoSaves) << "not a folder";
	app.engine().advanceClock(g_pastInterval);
	handleEarlierEvents(app);
	CHECK(!shown(app, "#project-error-dialog"));
	click(app, "#start-screen button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#start-screen"); }));
	app.engine().advanceClock(g_pastInterval);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));

	// A dialog that the user asks for meanwhile takes the error's place, and the error shows again at the next failure.
	app.keys().run("file.revert", Json::object(), app.main(), nullptr); // with unsaved changes
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	CHECK(!shown(app, "#project-error-dialog"));
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#discard-changes-dialog"); }));
	app.engine().advanceClock(g_pastInterval);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	closeError(app);
}

TEST_CASE("a failed auto save's error makes way for the error of a newer one and of a failed save", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path autoSaves = dir.path() / "Auto Saves";
	const fs::path notFolder = dir.path() / "file";
	std::ofstream(notFolder) << "not a folder";
	app.call("project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	app.call("track.add", {{"type", "audio"}});
	std::ofstream(autoSaves) << "not a folder";
	app.engine().advanceClock(g_pastInterval);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	const std::string first = errorMessage(app);

	// An auto save that fails for another reason while the error is open: the old error closes for the new one, which
	// says its own reason.
	fs::remove(autoSaves);
	blockSaving(autoSaves / "Song-01.bak");
	app.engine().advanceClock(g_pastInterval);
	REQUIRE(app.waitUntil([&app, &first] { return errorMessage(app) != first && !errorMessage(app).empty(); }));
	CHECK_THAT(errorMessage(app), ContainsSubstring("auto saved"));
	CHECK(elements(app, "#project-error-dialog").size() == 1);
	CHECK(shown(app, "#project-error-dialog"));

	// A save that fails meanwhile: its error takes the auto save's error's place.
	app.keys().run("file.saveAs", Json::object(), app.main(), nullptr);
	answer(app, {notFolder / "Song.dawproject"});
	REQUIRE(app.waitUntil([&app]
		{ return shown(app, "#project-error-dialog") && errorMessage(app).find("auto saved") == std::string::npos; }));
	CHECK(elements(app, "#project-error-dialog").size() == 1);
	closeError(app);

	// The auto save's error shows again at the next failure, although that is for the same reason.
	app.engine().advanceClock(g_pastInterval);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK_THAT(errorMessage(app), ContainsSubstring("auto saved"));
	closeError(app);
}

TEST_CASE("a failed auto save's error waits while other modal dialogs are open, and shows once they closed", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path autoSaves = dir.path() / "Auto Saves";
	app.call("project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	app.call("track.add", {{"type", "audio"}});
	std::ofstream(autoSaves) << "not a folder";

	REQUIRE(app.waitUntil([&app] { return elements(app, "#track-list .track-name").size() == 1; }));

	// The auto fades dialog and the studio setup over it are modal dialogs of the main window that aren't project
	// dialogs.
	app.keys().run("project.autoFades", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#auto-fades"); }));
	app.keys().run("dialog.studioSetup", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#studio-setup"); }));
	app.engine().advanceClock(g_pastInterval);
	handleEarlierEvents(app);
	CHECK(elements(app, "#project-error-dialog").empty());
	CHECK(shown(app, "#auto-fades"));

	// The studio setup closes, the auto fades dialog is still open: the error waits for it.
	click(app, "#studio-setup #cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#studio-setup"); }));
	handleEarlierEvents(app);
	CHECK(elements(app, "#project-error-dialog").empty());

	// Cancel closes the last one, and the error shows without another failure.
	click(app, "#auto-fades-cancel");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#auto-fades").empty(); }));
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK_THAT(errorMessage(app), ContainsSubstring("auto saved"));
	closeError(app);

	// Once per reason: an auto save that fails for the same reason while a dialog is open doesn't show it again.
	app.keys().run("project.autoFades", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#auto-fades"); }));
	app.engine().advanceClock(g_pastInterval);
	handleEarlierEvents(app);
	click(app, "#auto-fades-cancel");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#auto-fades").empty(); }));
	handleEarlierEvents(app);
	CHECK(elements(app, "#project-error-dialog").empty());
}

TEST_CASE("a failed auto save's error that waits shows once the modal dialog that kept it away hides", "[ui]")
{
	// GNUbase's own dialogs unload as they close (ui::closeDialog), but a Lua script can hide one through RmlUi's
	// plugin instead (#859).
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	app.call("project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	app.call("track.add", {{"type", "audio"}});
	std::ofstream(dir.path() / "Auto Saves") << "not a folder";
	REQUIRE(app.waitUntil([&app] { return elements(app, "#track-list .track-name").size() == 1; }));
	Rml::ElementDocument* modal =
		app.main().context().LoadDocumentFromMemory("<rml><head></head><body id=\"hiding-dialog\"></body></rml>");
	REQUIRE(modal != nullptr);
	modal->Show(Rml::ModalFlag::Modal);
	app.engine().advanceClock(g_pastInterval);
	handleEarlierEvents(app);
	CHECK(elements(app, "#project-error-dialog").empty());

	modal->Hide();
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK_THAT(errorMessage(app), ContainsSubstring("auto saved"));
	closeError(app);
	modal->Close();
}

TEST_CASE(
	"a failed auto save's error that waits doesn't take the place of a newer one's that came as the dialog closed",
	"[ui]")
{
	// The dialog closes from a task the shell runs, and the next failure, for another reason, reaches the UI in the
	// same step: the error that waited opens a step after the newer one, which it mustn't replace (#859).
	test::UiApp app({900, 640});
	app.appUi().showProject();
	Client client(app.engine());
	const test::TempDir dir;
	const fs::path autoSaves = errorWaitsForAutoFades(app, dir);
	fs::remove(autoSaves);
	blockSaving(autoSaves / "Song-01.bak");
	const std::string newer = reject(client, "project.autoSave");
	bool closed = false;
	app.shell().post([&app, &closed] { closed = closeDocumentOf(app, "auto-fades"); });
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK(closed);
	handleEarlierEvents(app);
	CHECK_THAT(errorMessage(app), ContainsSubstring(newer));
	CHECK(elements(app, "#project-error-dialog").size() == 1);
	closeError(app);
}

TEST_CASE("a failed auto save's error that opens drops the one that waits", "[ui]")
{
	// The next failure, for another reason, reaches the UI in the step that closes the dialog, before it closes: its
	// error opens first, and the older one that waited doesn't show after it (#848, #859).
	test::UiApp app({900, 640});
	app.appUi().showProject();
	Client client(app.engine());
	const test::TempDir dir;
	const fs::path autoSaves = errorWaitsForAutoFades(app, dir);
	fs::remove(autoSaves);
	blockSaving(autoSaves / "Song-01.bak");
	const std::string newer = reject(client, "project.autoSave");
	// A task of every step, after the one that hands on the engine's events (ui/enginebinding.h), which the shell
	// registered first. Shared, as the shell keeps the task until it goes.
	const auto armed = std::make_shared<bool>(true);
	const auto closed = std::make_shared<bool>(false);
	app.shell().eachStep(
		[&app, armed, closed]
		{
			if (*armed)
				*closed = closeDocumentOf(app, "auto-fades");
			*armed = false;
			return false;
		});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK(*closed);
	handleEarlierEvents(app);
	CHECK_THAT(errorMessage(app), ContainsSubstring(newer));
	CHECK(elements(app, "#project-error-dialog").size() == 1);
	closeError(app);
}

TEST_CASE("the app ends while a failed auto save's error waits for a dialog", "[ui]")
{
	// The auto fades dialog unloads as the shell closes its windows, after ProjectFiles went, which stopped listening
	// to it (#859).
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	errorWaitsForAutoFades(app, dir);
	CHECK(shown(app, "#auto-fades"));
}

TEST_CASE("a failed auto save's error that waits for a dialog is dropped once auto save works or the project was saved "
		  "or opened",
	"[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	Client client(app.engine());
	AutoSaveEvents events(app.engine());
	const test::TempDir dir;
	const fs::path autoSaves = dir.path() / "Auto Saves";
	app.call("project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	app.call("track.add", {{"type", "audio"}});
	std::ofstream(autoSaves) << "not a folder";
	REQUIRE(app.waitUntil([&app] { return elements(app, "#track-list .track-name").size() == 1; }));

	const auto lastEvent = [&events, &client]
	{
		const std::vector<std::string> names = events.names(client);
		return names.empty() ? std::string() : names.back();
	};
	const auto openAutoFades = [&app]
	{
		app.keys().run("project.autoFades", Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&app] { return shown(app, "#auto-fades"); }));
	};
	const auto failWhileOpen = [&app, &openAutoFades, &lastEvent]
	{
		openAutoFades();
		app.engine().advanceClock(g_pastInterval);
		CHECK(lastEvent() == "project.autoSaveFailed");
		handleEarlierEvents(app);
		CHECK(elements(app, "#project-error-dialog").empty());
	};
	const auto closeAndCheck = [&app]
	{
		click(app, "#auto-fades-cancel");
		REQUIRE(app.waitUntil([&app] { return elements(app, "#auto-fades").empty(); }));
		handleEarlierEvents(app);
		CHECK(elements(app, "#project-error-dialog").empty());
	};

	// The next auto save succeeds while the dialog is open: the error is out of date when it closes.
	failWhileOpen();
	fs::remove(autoSaves);
	app.engine().advanceClock(g_pastInterval);
	CHECK(lastEvent() == "project.autoSaved");
	handleEarlierEvents(app);
	closeAndCheck();

	// The project is saved while the dialog is open.
	blockSaving(autoSaves / "Song-02.bak");
	failWhileOpen();
	const size_t saved = elements(app, "#track-list .track-name").size();
	app.call("project.save");
	handleEarlierEvents(app);
	closeAndCheck();

	// An auto save fails and the next succeeds before the UI hears of either.
	openAutoFades();
	CHECK(!client.call("project.autoSave").ok());
	fs::remove_all(fs::u8path((autoSaves / "Song-02.bak").u8string() + ".saving"));
	CHECK(client.call("project.autoSave").ok());
	handleEarlierEvents(app);
	CHECK(elements(app, "#project-error-dialog").empty());
	closeAndCheck();

	// The project is opened again while the dialog is open: File > Revert.
	blockSaving(autoSaves / "Song-03.bak");
	failWhileOpen();
	app.call("project.revert");
	REQUIRE(app.waitUntil([&app, saved] { return elements(app, "#track-list .track-name").size() == saved; }));
	closeAndCheck();
}

TEST_CASE("a modal dialog in a panel's own window doesn't keep a failed auto save's error away", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path autoSaves = dir.path() / "Auto Saves";
	app.call("project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	app.call("track.add", {{"type", "audio"}});
	std::ofstream(autoSaves) << "not a folder";
	REQUIRE(app.waitUntil([&app] { return elements(app, "#track-list .track-name").size() == 1; }));

	app.appUi().docking().setFloating("history", true);
	const gnubase::ui::Window* floating = app.appUi().docking().windowOf("history");
	REQUIRE(floating != nullptr);
	const gnubase::ui::WindowId panel = floating->id();
	gnubase::ui::Window* window = app.shell().find(panel);
	REQUIRE(window != nullptr);
	app.keys().run("project.autoFades", Json::object(), *window, nullptr);
	const auto autoFadesInPanel = [&app, panel]
	{
		const Json found = app.ui().dom(panel, "#auto-fades", 0).at("elements");
		return found.size() == 1 && found[0].at("visible").get<bool>();
	};
	REQUIRE(app.waitUntil(autoFadesInPanel));

	// The error opens in the main window, whose documents have no other modal dialog.
	app.engine().advanceClock(g_pastInterval);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK_THAT(errorMessage(app), ContainsSubstring("auto saved"));
	CHECK(autoFadesInPanel());
	closeError(app);
}

TEST_CASE("File > Open and Revert ask before unsaved changes are discarded", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	app.call("track.add", {{"type", "audio"}});
	app.call("project.save", {{"path", utf8(file)}});
	app.call("project.new");
	app.call("track.add", {{"type", "midi"}});
	app.call("track.add", {{"type", "midi"}});

	fileMenu(app, "file.open");
	CHECK(answer(app, {file}).kind == gnubase::ui::FileDialogKind::Open);
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#discard-changes-dialog"); }));
	CHECK(app.call("project.get").at("tracks").size() == 2); // kept

	fileMenu(app, "file.open");
	answer(app, {file});
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").size() == 1; }));
	CHECK(location(app) == utf8(fs::absolute(file)));

	// Revert: without changes at once, with changes once the user agrees.
	app.call("track.add", {{"type", "audio"}});
	REQUIRE(app.waitUntil([&app] { return !disabled(app, "menuitem[command=\"file.revert\"]"); }));
	fileMenu(app, "file.revert");
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").size() == 1; }));

	app.call("project.new");
	REQUIRE(app.waitUntil([&app] { return disabled(app, "menuitem[command=\"file.revert\"]"); })); // no file

	// An auto save opens untitled: there is nothing to revert to, and Save asks where instead of overwriting it.
	app.call("project.load", {{"path", utf8(file)}});
	REQUIRE(app.waitUntil([&app] { return !disabled(app, "menuitem[command=\"file.revert\"]"); }));
	app.call("track.add", {{"type", "audio"}});
	const fs::path autoSave = fs::u8path(app.call("project.autoSave").at("file").get<std::string>());
	const fs::file_time_type autoSaved = fs::last_write_time(autoSave);
	fileMenu(app, "file.open");
	answer(app, {autoSave});
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return disabled(app, "menuitem[command=\"file.revert\"]"); }));
	CHECK(location(app).is_null());
	// It proposes the project file the auto save was made of (#635), which the OS's dialog asks before it replaces.
	fileMenu(app, "file.save");
	const gnubase::ui::FileDialog save = answer(app, {});
	CHECK(save.kind == gnubase::ui::FileDialogKind::Save);
	CHECK(utf8(save.location) == utf8(fs::absolute(file)));
	CHECK(location(app).is_null());
	// Compared into a bool: Catch2 can't print a file time where libc++ counts it in __int128 (macOS).
	const bool autoSaveUntouched = fs::last_write_time(autoSave) == autoSaved;
	CHECK(autoSaveUntouched);
}

TEST_CASE("closing the main window or quitting through the OS asks before unsaved changes are discarded", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	// The main window's close button or Alt+F4, or SDL's quit request, as from the macOS app menu's Quit.
	SDL_Event request{};
	request.type = GENERATE(as<Uint32>(), SDL_EVENT_WINDOW_CLOSE_REQUESTED, SDL_EVENT_QUIT);
	request.window.windowID = app.main().id();

	SECTION("without unsaved changes it quits at once")
	{
		REQUIRE(SDL_PushEvent(&request));
		REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
	}
	SECTION("with unsaved changes Cancel keeps GNUbase running, and Discard quits")
	{
		app.call("track.add", {{"type", "audio"}});
		REQUIRE(SDL_PushEvent(&request));
		REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
		click(app, "#discard-changes-dialog button[result=cancel]");
		REQUIRE(app.waitUntil([&app] { return !shown(app, "#discard-changes-dialog"); }));
		app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(app.shell().running());
		CHECK(app.call("project.get").at("tracks").size() == 1); // kept
		CHECK(app.call("project.revision").at("modified").get<bool>());

		REQUIRE(SDL_PushEvent(&request));
		click(app, "#discard-changes");
		REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
	}
	SECTION("a dialog that is open closes for the question")
	{
		app.call("track.add", {{"type", "audio"}});
		fileMenu(app, "file.new");
		REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
		REQUIRE(SDL_PushEvent(&request));
		click(app, "#discard-changes");
		REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
	}
}

TEST_CASE("a signal or a lost display server quits without the unsaved changes question, after auto saving the "
		  "unsaved changes",
	"[ui]")
{
	const int signal = GENERATE(SIGINT, SIGTERM, 0); // 0: the display server is gone (#3408)
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	app.call("track.add", {{"type", "audio"}, {"name", "Saved"}});
	app.call("project.save", {{"path", file.u8string()}});
	const std::string saved = test::readText(file);
	app.call("track.add", {{"type", "audio"}, {"name", "Unsaved"}});
	REQUIRE(app.call("project.revision").at("modified").get<bool>());

	if (signal != 0)
	{
		REQUIRE(std::raise(signal) == 0);
	}
	else
	{
		// SDL's own quit request, as from its Wayland driver then, asks no question either.
		app.appUi().windows().displayLost();
		SDL_Event request{};
		request.type = SDL_EVENT_QUIT;
		REQUIRE(SDL_PushEvent(&request));
	}
	bool asked = false;
	REQUIRE(app.waitUntil(
		[&app, &asked]
		{
			if (app.shell().running() && question(app) != nullptr)
				asked = true;
			return !app.shell().running();
		},
		std::chrono::seconds(30)));
	CHECK(!asked);
	const fs::path autoSave = dir.path() / "Auto Saves" / "Song-01.bak";
	REQUIRE(fs::is_regular_file(autoSave));
	CHECK(test::readText(file) == saved); // the project file isn't overwritten
	Engine verify(gnubase::audio::makeBackends(), dir.path() / "verify");
	Client client(verify);
	run(client, "project.load", {{"path", autoSave.u8string()}});
	CHECK(run(client, "project.get").at("tracks").size() == 2);
}

namespace
{
	// Saves the project as file with a record-enabled audio track in it, starts the device and records.
	void recordInto(test::UiApp& app, const fs::path& file)
	{
		app.call("settings.set", {{"key", "audio.autoMonitoring"}, {"value", "manual"}});
		const Json added = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}});
		app.call("channel.set", {{"channel", added.at("channel").at("id")}, {"recordEnable", true}});
		app.call("project.save", {{"path", utf8(file)}});
		app.call("audio.start");
		app.call("transport.record");
	}

	// The same, until something is recorded.
	void recordTakeInto(test::UiApp& app, const fs::path& file)
	{
		recordInto(app, file);
		REQUIRE(app.waitUntil([&app] { return !app.call("recording.get").at("tracks").empty(); }));
		REQUIRE(!app.call("project.revision").at("modified").get<bool>());
	}

	bool recording(test::UiApp& app)
	{
		return app.call("transport.get").at("recording").get<bool>();
	}

	std::string errorShown(test::UiApp& app)
	{
		return app.ui().dom(std::nullopt, "#project-error-message", 0).at("elements")[0].value("text", "");
	}
}

TEST_CASE("quitting or closing the project while recording ends the recording and asks with its take (#3289)", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	recordTakeInto(app, file);
	const bool quits = GENERATE(true, false);
	const auto leave = [&app, quits]
	{
		SDL_Event request{};
		request.type = SDL_EVENT_QUIT;
		if (quits)
			REQUIRE(SDL_PushEvent(&request));
		else
			fileMenu(app, "file.close");
	};

	leave();
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	CHECK(!recording(app));
	CHECK(app.call("project.get").at("audioEvents").size() == 1);
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#discard-changes-dialog"); }));

	// Saved, the project has the take, and leaving it asks nothing more.
	app.call("project.save");
	leave();
	if (quits)
		REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
	else
		REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	Engine verify(gnubase::audio::makeBackends(), dir.path() / "verify");
	Client client(verify);
	run(client, "project.load", {{"path", utf8(file)}});
	CHECK(run(client, "project.get").at("audioEvents").size() == 1);
}

TEST_CASE("quitting doesn't end a locked recording, and says so (#3289)", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	app.call("transport.set", {{"lockRecord", true}});
	recordTakeInto(app, dir.path() / "Song.dawproject");
	app.shell().requestQuit();
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK_THAT(errorShown(app), ContainsSubstring("Recording is locked"));
	click(app, "#project-error-dialog button");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-error-dialog"); }));
	CHECK(recording(app));
	CHECK(app.shell().running());

	// Unlocked, it asks as ever.
	app.call("transport.set", {{"lockRecord", false}});
	app.shell().requestQuit();
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
}

TEST_CASE("a signal that quits while recording auto saves the project with the take (#3289)", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	app.call("transport.set", {{"lockRecord", true}}); // nobody is there to confirm
	recordTakeInto(app, dir.path() / "Song.dawproject");
	REQUIRE(std::raise(SIGTERM) == 0);
	REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }, std::chrono::seconds(30)));
	Engine verify(gnubase::audio::makeBackends(), dir.path() / "verify");
	Client client(verify);
	run(client, "project.load", {{"path", utf8(dir.path() / "Auto Saves" / "Song-01.bak")}});
	CHECK(run(client, "project.get").at("audioEvents").size() == 1);
}

TEST_CASE("the user hears why a recording failed, also when quitting ends it (#3288)", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	// A file is where the project's media folder would be, so nothing can be written.
	std::ofstream(dir.path() / "Audio") << "not a folder";
	recordInto(app, dir.path() / "Song.dawproject");
	SECTION("while it records")
	{
		REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
		CHECK_THAT(errorShown(app), ContainsSubstring("can't create the record folder"));
	}
	SECTION("before it quits")
	{
		// Something is recorded, and the UI hears nothing of it yet, as it doesn't step here.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (app.call("transport.get").at("position").get<int64_t>() < 4800)
		{
			REQUIRE(std::chrono::steady_clock::now() < deadline);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		app.shell().requestQuit();
		REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
		CHECK_THAT(errorShown(app), ContainsSubstring("can't create the record folder"));
		CHECK(app.shell().running());
		click(app, "#project-error-dialog button");
		REQUIRE(app.waitUntil([&app] { return !app.shell().running(); })); // nothing is unsaved
	}
}

TEST_CASE("the user reads that a locked track's take isn't added before quitting (#3288)", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	recordTakeInto(app, dir.path() / "Song.dawproject");
	const Json track = app.call("recording.get").at("tracks").at(0).at("track");
	// Another track, record-enabled too late for this recording, keeps it going when the one that records is locked.
	const Json other = app.call("track.add", {{"type", "audio"}});
	app.call("channel.set", {{"channel", other.at("channel").at("id")}, {"recordEnable", true}});
	app.call("track.set", {{"track", track}, {"lock", true}});
	app.call("project.save");
	REQUIRE(recording(app));
	REQUIRE(!app.call("recording.get").at("tracks").empty());
	REQUIRE(!shown(app, "#project-error-dialog"));
	app.shell().requestQuit();
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK_THAT(errorShown(app), ContainsSubstring("is locked"));
	// Nothing is unsaved, but it doesn't quit behind the message.
	CHECK(!app.waitUntil([&app] { return !app.shell().running(); }, std::chrono::milliseconds(500)));
	click(app, "#project-error-dialog button");
	REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
}

TEST_CASE("the user hears what a recording lost, in one message (#3288)", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.engine().broadcast("recording.failed", {{"reason", "can't write Audio.wav: the disk is full"}});
	app.engine().broadcast("recording.inputLost", {{"frames", 12000}, {"seconds", 0.25}, {"midiEvents", 0}});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	REQUIRE(app.waitUntil([&app] { return errorShown(app).find("0.250 s") != std::string::npos; }));
	CHECK_THAT(errorShown(app), ContainsSubstring("the disk is full"));
	// What comes while it shows joins it.
	app.engine().broadcast("recording.inputLost", {{"frames", 0}, {"seconds", 0.0}, {"midiEvents", 3}});
	REQUIRE(app.waitUntil([&app] { return errorShown(app).find("3 MIDI events") != std::string::npos; }));
	click(app, "#project-error-dialog button");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-error-dialog"); }));

	// Read once, it is gone from the next message.
	app.engine().broadcast("recording.inputLost", {{"frames", 0}, {"seconds", 0.0}, {"midiEvents", 1}});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK_THAT(errorShown(app), ContainsSubstring("1 MIDI event") && !ContainsSubstring("the disk is full"));
}

TEST_CASE(
	"closing the last window asks one question for SDL's close and quit requests, and for requests after them", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("track.add", {{"type", "audio"}});

	closeLastWindow(app);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	Rml::Element* first = question(app);
	const Rml::ObserverPtr<Rml::Element> asked =
		first != nullptr ? first->GetObserverPtr() : Rml::ObserverPtr<Rml::Element>();
	REQUIRE(asked.get() != nullptr);
	// Asking again while the question is open, by closing the window or through MCP's ui_close, keeps it as it is.
	closeLastWindow(app);
	app.ui().close(std::nullopt, true);
	app.ui().close(std::nullopt, false);
	app.call("project.revision"); // after the engine answered whatever these asked
	for (int i = 0; i < 5; ++i)
		app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(app, "#discard-changes-dialog").size() == 1);
	CHECK(asked.get() != nullptr);
	CHECK(asked.get() == question(app));

	// Cancel keeps GNUbase running with the changes.
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#discard-changes-dialog"); }));
	for (int i = 0; i < 5; ++i)
		app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(app.shell().running());
	CHECK(question(app) == nullptr);
	CHECK(app.call("project.get").at("tracks").size() == 1);
	CHECK(app.call("project.revision").at("modified").get<bool>());

	// The next request asks again, and Discard quits.
	closeLastWindow(app);
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
}

TEST_CASE("a quit request brings the window with the question to the front, also when asked again", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("track.add", {{"type", "audio"}});
	const gnubase::ui::WindowId main = app.main().id();

	// The OS's quit request while the main window is minimized: the question restores it.
	const bool minimized = minimizeWindow(app, main);
	app.ui().close(std::nullopt, true);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	CHECK(!minimizedWindow(main));
	CHECK(app.ui().dom(main, "#discard-changes-dialog", 0).at("elements").size() == 1);
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#discard-changes-dialog"); }));

	// File > Quit's key in a panel's own window asks there; a further request brings that window to the front.
	app.appUi().docking().setFloating("history", true);
	const gnubase::ui::Window* floating = app.appUi().docking().windowOf("history");
	REQUIRE(floating != nullptr);
	const gnubase::ui::WindowId panel = floating->id();
	gnubase::ui::Window* window = app.shell().find(panel);
	REQUIRE(window != nullptr);
	app.keys().run("file.quit", Json::object(), *window, nullptr);
	REQUIRE(app.waitUntil(
		[&app, panel] { return app.ui().dom(panel, "#discard-changes-dialog", 0).at("elements").size() == 1; }));
	app.call("project.revision"); // after the engine answered the question's second look
	if (minimized)
		minimizeWindow(app, panel);
	app.ui().close(std::nullopt, true);
	REQUIRE(app.waitUntil([panel] { return !minimizedWindow(panel); }));
	app.shell().step(std::chrono::milliseconds(0)); // where nothing was minimized: the request is handled
	CHECK(app.ui().dom(panel, "#discard-changes-dialog", 0).at("elements").size() == 1);
	CHECK(!shown(app, "#discard-changes-dialog")); // still one question, not in the main window
}

TEST_CASE("a quit request right after Cancel asks again, before the answered question is gone", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("track.add", {{"type", "audio"}});

	closeLastWindow(app);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	Rml::Element* first = question(app);
	const Rml::ObserverPtr<Rml::Element> answered =
		first != nullptr ? first->GetObserverPtr() : Rml::ObserverPtr<Rml::Element>();
	REQUIRE(answered.get() != nullptr);
	app.call("project.revision"); // after the engine answered the question's second look
	app.shell().step(std::chrono::milliseconds(0));

	// Cancel and ask again without a step in between: RmlUi still holds the answered document, which the request
	// must not take for its question.
	app.ui().click(std::nullopt, {"#discard-changes-dialog button[result=cancel]", 0, std::nullopt},
		gnubase::ui::MouseButton::Left, 1, {});
	app.keys().run("file.quit", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&answered] { return answered.get() == nullptr; }));
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	REQUIRE(app.shell().running());
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
}

TEST_CASE("a quit question cancelled before the engine answered its second look lets the next quit request ask", "[ui]")
{
	test::CommandHolds holds; // declared before the app: its engine's command thread waits in hold()
	test::UiApp app({900, 640});
	const test::ReleaseHolds releaseHolds{holds};
	app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", CommandInfo{}.parameters, Json::object(), false},
		[&holds](CommandContext&) { return holds.hold(); });
	Client holder(app.engine(), "holder");
	app.appUi().showProject();
	app.call("track.add", {{"type", "audio"}});
	gnubase::ui::EngineBinding& binding = app.appUi().binding();

	// The engine answers whether to ask, and then holds: the question opens, and the engine answers its second look
	// at project.revision only once the test lets it go, as on a busy machine.
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	app.ui().close(std::nullopt, false);
	REQUIRE(app.waitUntil([&binding] { return binding.waiting("recording.finish") != 0; }));
	holder.send("test.hold");
	holds.release(1); // no recording runs
	REQUIRE(app.waitUntil([&binding] { return binding.waiting("project.revision") != 0; }));
	holder.send("test.hold");
	holds.release(2);
	REQUIRE(holds.waitEntered(3));
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));

	// Cancel before the engine answered, and quit again, as dialog.lua's test does at once (#1454): the request asks
	// again instead of finding the question still coming.
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#discard-changes-dialog"); }));
	app.ui().close(std::nullopt, true);
	for (int i = 0; i < 5; ++i)
		app.shell().step(std::chrono::milliseconds(0));
	holds.release(3);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
}

TEST_CASE("a quit question that goes with its window doesn't keep the next quit request from asking", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	app.call("track.add", {{"type", "audio"}});
	// File > Quit's key in a panel's own window asks there.
	app.appUi().docking().setFloating("history", true);
	const gnubase::ui::Window* floating = app.appUi().docking().windowOf("history");
	REQUIRE(floating != nullptr);
	const gnubase::ui::WindowId panel = floating->id();
	gnubase::ui::Window* window = app.shell().find(panel);
	REQUIRE(window != nullptr);
	app.keys().run("file.quit", Json::object(), *window, nullptr);
	REQUIRE(app.waitUntil(
		[&app, panel] { return app.ui().dom(panel, "#discard-changes-dialog", 0).at("elements").size() == 1; }));

	// Closing the window, which docks the panel again, takes the question along unanswered.
	app.ui().close(panel, false);
	REQUIRE(app.waitUntil([&app, panel] { return app.shell().find(panel) == nullptr; }));
	CHECK(app.appUi().docking().windowOf("history") == nullptr); // the panel is docked again
	REQUIRE(app.shell().running());

	closeLastWindow(app);
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
}

TEST_CASE("a failed auto save's error makes way for the quit question, and waits while the question is open", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path autoSaves = dir.path() / "Auto Saves";
	app.call("project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	app.call("track.add", {{"type", "audio"}});
	std::ofstream(autoSaves) << "not a folder";
	app.engine().advanceClock(g_pastInterval);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));

	// A quit request closes the error for its question.
	closeLastWindow(app);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	CHECK(elements(app, "#project-error-dialog").empty());
	Rml::Element* first = question(app);
	const Rml::ObserverPtr<Rml::Element> asked =
		first != nullptr ? first->GetObserverPtr() : Rml::ObserverPtr<Rml::Element>();
	REQUIRE(asked.get() != nullptr);

	// An auto save that fails for another reason while the question is open leaves it open, and so does another quit
	// request.
	fs::remove(autoSaves);
	blockSaving(autoSaves / "Song-01.bak");
	app.engine().advanceClock(g_pastInterval);
	handleEarlierEvents(app);
	closeLastWindow(app);
	app.call("project.revision");
	for (int i = 0; i < 5; ++i)
		app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(app, "#project-error-dialog").empty());
	CHECK(elements(app, "#discard-changes-dialog").size() == 1);
	CHECK(asked.get() == question(app));

	// Cancel keeps GNUbase running; the error shows at the next failure, and the next quit request asks again.
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#discard-changes-dialog"); }));
	REQUIRE(app.shell().running());
	app.engine().advanceClock(g_pastInterval);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	closeLastWindow(app);
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
}

TEST_CASE("the unsaved changes question and a failed command's error wait while another project dialog is open", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	app.call("project.save", {{"path", utf8(file)}});
	app.call("track.add", {{"type", "audio"}});

	// File > Open through its key in another window, or MCP, while the start screen is open: the question waits for
	// it instead of being dropped with the project that was to open.
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	app.keys().run("file.open", Json::object(), app.main(), nullptr);
	answer(app, {file});
	app.call("project.revision"); // after the engine answered what Open asked
	for (int i = 0; i < 5; ++i)
		app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(app, "#discard-changes-dialog").empty());
	click(app, "#start-screen button[result=cancel]");
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").empty(); }));

	// A save that fails while Save as Template is open shows its error once the dialog closed.
	const fs::path notFolder = dir.path() / "file";
	std::ofstream(notFolder) << "not a folder";
	fileMenu(app, "file.saveTemplate");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#save-template-dialog"); }));
	app.keys().run("file.saveAs", Json::object(), app.main(), nullptr);
	answer(app, {notFolder / "Other.dawproject"});
	app.call("project.revision");
	for (int i = 0; i < 5; ++i)
		app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(app, "#project-error-dialog").empty());
	click(app, "#save-template-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	closeError(app);
	CHECK(location(app) == utf8(fs::absolute(file)));
}

namespace
{
	// The history panel in a window of its own, as the tests around here take a panel's own window.
	gnubase::ui::Window& panelWindow(test::UiApp& app)
	{
		app.appUi().docking().setFloating("history", true);
		const gnubase::ui::Window* floating = app.appUi().docking().windowOf("history");
		REQUIRE(floating != nullptr);
		gnubase::ui::Window* window = app.shell().find(floating->id());
		REQUIRE(window != nullptr);
		return *window;
	}

	// Lets the shell run what it posted and the engine answered before, as the waiting tests above do.
	void settle(test::UiApp& app)
	{
		// Twice, as the unsaved changes question sends recording.finish first and project.revision once it is answered.
		for (int round = 0; round < 2; ++round)
		{
			app.call("project.revision"); // after the engine answered whatever the UI asked
			for (int i = 0; i < 5; ++i)
				app.shell().step(std::chrono::milliseconds(0));
		}
	}
}

TEST_CASE("a quit request drops the questions and start screens that wait, so that its question is next", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	app.call("project.save", {{"path", utf8(file)}});
	app.call("track.add", {{"type", "audio"}});

	// File > Open's question waits while the start screen is open.
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	app.keys().run("file.open", Json::object(), app.main(), nullptr);
	answer(app, {file});
	settle(app);
	CHECK(elements(app, "#discard-changes-dialog").empty());

	// The quit request closes the start screen and drops the question that waits: its own question opens, and one
	// Discard quits instead of opening the project the dropped question was about and asking again.
	closeLastWindow(app);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
}

TEST_CASE("an error whose window closed while it waited shows in the main window", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path notFolder = dir.path() / "file";
	std::ofstream(notFolder) << "not a folder";

	// A save asked for in a panel's own window fails while the start screen is open: its error waits for it.
	gnubase::ui::Window& panel = panelWindow(app);
	const gnubase::ui::WindowId panelId = panel.id();
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	app.keys().run("file.saveAs", Json::object(), panel, nullptr);
	answer(app, {notFolder / "Song.dawproject"});
	settle(app);
	CHECK(elements(app, "#project-error-dialog").empty());

	// Closing the panel window takes the error's window along before the start screen closes: the error shows in
	// the main window instead of only being logged, so that the failed save isn't taken for done.
	app.ui().close(panelId, false);
	REQUIRE(app.waitUntil([&app, panelId] { return app.shell().find(panelId) == nullptr; }));
	click(app, "#start-screen button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK(!errorMessage(app).empty());
	closeError(app);
}

TEST_CASE("Save As asks before it replaces a file in the main window once the window it was asked in closed", "[ui]")
{
	// Else the save the user asked for would be dropped without a word (#798).
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path final = dir.path() / "Final.dawproject";
	const fs::path other = dir.path() / "Other.dawproject";
	app.call("project.save", {{"path", utf8(final)}});
	app.call("project.save", {{"path", utf8(other)}});
	gnubase::ui::Window& panel = panelWindow(app);
	const gnubase::ui::WindowId panelId = panel.id();
	const auto closePanel = [&app, panelId]
	{
		app.ui().close(panelId, false);
		REQUIRE(app.waitUntil([&app, panelId] { return app.shell().find(panelId) == nullptr; }));
	};

	SECTION("before the file dialog answers")
	{
		app.keys().run("file.saveAs", Json::object(), panel, nullptr);
		REQUIRE(app.waitUntil([&app] { return app.shell().fileDialogs().size() == 1; }));
		closePanel();
		answer(app, {dir.path() / "Final."});
	}
	SECTION("while the question waits for the start screen")
	{
		app.appUi().openStartScreen();
		REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
		app.keys().run("file.saveAs", Json::object(), panel, nullptr);
		answer(app, {dir.path() / "Final"});
		settle(app);
		CHECK(elements(app, "#replace-file-dialog").empty());
		closePanel();
		click(app, "#start-screen button[result=cancel]");
	}
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json found = app.ui().dom(app.main().id(), "#replace-file-dialog", 0).at("elements");
			return found.size() == 1 && found[0].at("visible").get<bool>();
		}));
	click(app, "#replace-file");
	REQUIRE(app.waitUntil([&app, &final] { return location(app) == utf8(fs::absolute(final)); }));
}

TEST_CASE("a question that waited doesn't ask once the project was saved meanwhile", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path other = dir.path() / "Other.dawproject";
	app.call("track.add", {{"type", "audio"}});
	app.call("project.save", {{"path", utf8(other)}}); // one track
	app.call("project.new");
	app.call("track.add", {{"type", "audio"}});
	app.call("track.add", {{"type", "audio"}});

	// File > Open's question waits while the start screen is open.
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	app.keys().run("file.open", Json::object(), app.main(), nullptr);
	answer(app, {other});
	settle(app);
	CHECK(elements(app, "#discard-changes-dialog").empty());

	// The project is saved while the question waits: once the start screen closes, there is nothing left to
	// discard, so the project opens without the question.
	app.call("project.save", {{"path", utf8(dir.path() / "Song.dawproject")}});
	click(app, "#start-screen button[result=cancel]");
	REQUIRE(app.waitUntil([&app, &other] { return location(app) == utf8(fs::absolute(other)); }));
	CHECK(app.call("project.get").at("tracks").size() == 1);
	CHECK(!shown(app, "#discard-changes-dialog"));
}

TEST_CASE("a quit question that waits and goes with its window lets the next quit request ask again", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path notFolder = dir.path() / "file";
	std::ofstream(notFolder) << "not a folder";
	app.call("track.add", {{"type", "audio"}});

	// A save that fails leaves its error waiting while Save as Template is open.
	fileMenu(app, "file.saveTemplate");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#save-template-dialog"); }));
	app.keys().run("file.saveAs", Json::object(), app.main(), nullptr);
	answer(app, {notFolder / "Song.dawproject"});
	settle(app);
	CHECK(elements(app, "#project-error-dialog").empty());

	// Quit in a panel's own window: the error stays and opens as Save as Template closes, and the question waits
	// behind it for the panel's window.
	gnubase::ui::Window& panel = panelWindow(app);
	const gnubase::ui::WindowId panelId = panel.id();
	app.keys().run("file.quit", Json::object(), panel, nullptr);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	settle(app);
	CHECK(elements(app, "#discard-changes-dialog").empty());

	// Closing the panel window takes the question that waits along: it is skipped, which leaves GNUbase running
	// and lets the next quit request ask again.
	app.ui().close(panelId, false);
	REQUIRE(app.waitUntil([&app, panelId] { return app.shell().find(panelId) == nullptr; }));
	closeError(app);
	settle(app);
	REQUIRE(app.shell().running());
	CHECK(elements(app, "#discard-changes-dialog").empty());

	closeLastWindow(app);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
}

TEST_CASE(
	"a quit question that opens after a newer question came still answers, so Cancel leaves quitting working", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	app.call("project.save", {{"path", utf8(file)}});
	app.call("track.add", {{"type", "audio"}});
	const fs::path notFolder = dir.path() / "file";
	std::ofstream(notFolder) << "not a folder";

	// A failed save's error waits while Save as Template is open.
	fileMenu(app, "file.saveTemplate");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#save-template-dialog"); }));
	app.keys().run("file.saveAs", Json::object(), app.main(), nullptr);
	answer(app, {notFolder / "Other.dawproject"});
	settle(app);
	CHECK(elements(app, "#project-error-dialog").empty());

	// Quit: Save as Template closes for the error, and the quit question waits behind the error.
	app.keys().run("file.quit", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	settle(app);
	CHECK(elements(app, "#discard-changes-dialog").empty());

	// File > Open comes before the error is dismissed: its question is the newer one, waiting behind the quit's.
	app.keys().run("file.open", Json::object(), app.main(), nullptr);
	answer(app, {file});
	settle(app);
	CHECK(elements(app, "#discard-changes-dialog").empty());

	// The error is dismissed and the quit question opens, although a newer question came: its asked runs, so that
	// Cancel doesn't leave GNUbase unable to quit.
	closeError(app);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	settle(app); // the question's second look at project.revision answered by now
	Rml::Element* first = question(app);
	const Rml::ObserverPtr<Rml::Element> quitQuestion =
		first != nullptr ? first->GetObserverPtr() : Rml::ObserverPtr<Rml::Element>();
	REQUIRE(quitQuestion.get() != nullptr);
	click(app, "#discard-changes-dialog button[result=cancel]");

	// The newer question opens in its turn, another document; Cancel answers it too.
	REQUIRE(app.waitUntil(
		[&app, &quitQuestion] { return question(app) != nullptr && question(app) != quitQuestion.get(); }));
	settle(app);
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#discard-changes-dialog"); }));
	REQUIRE(app.shell().running());

	// The next quit request asks again, and Discard quits.
	closeLastWindow(app);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
}

TEST_CASE("a dialog that goes with its window lets the next one open", "[ui]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	app.call("project.save", {{"path", utf8(file)}});
	app.call("track.add", {{"type", "audio"}});

	// The start screen in a panel's own window keeps File > Open's question in the main window waiting.
	gnubase::ui::Window& panel = panelWindow(app);
	const gnubase::ui::WindowId panelId = panel.id();
	app.keys().run("file.new", Json::object(), panel, nullptr);
	REQUIRE(app.waitUntil(
		[&app, panelId] { return app.ui().dom(panelId, "#start-screen", 0).at("elements").size() == 1; }));
	app.keys().run("file.open", Json::object(), app.main(), nullptr);
	answer(app, {file});
	settle(app);
	CHECK(elements(app, "#discard-changes-dialog").empty());

	// Closing the panel window takes the start screen along: the question opens in the main window.
	app.ui().close(panelId, false);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").empty(); }));
}

TEST_CASE("the dialogs that wait open in the order they came", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	app.call("project.save", {{"path", utf8(file)}});
	app.call("track.add", {{"type", "audio"}});
	const fs::path notFolder = dir.path() / "file";
	std::ofstream(notFolder) << "not a folder";

	// While the start screen is open, File > Open's question comes first and a failed save's error second.
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	app.keys().run("file.open", Json::object(), app.main(), nullptr);
	answer(app, {file});
	settle(app); // the question comes once a recording would have ended
	app.keys().run("file.saveAs", Json::object(), app.main(), nullptr);
	answer(app, {notFolder / "Other.dawproject"});
	settle(app);
	CHECK(elements(app, "#discard-changes-dialog").empty());
	CHECK(elements(app, "#project-error-dialog").empty());

	// Once the start screen closes, the question opens first, and the error follows it.
	click(app, "#start-screen button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	CHECK(elements(app, "#project-error-dialog").empty());
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	closeError(app);
}

TEST_CASE("the start screen creates projects, from templates too, and opens recent ones", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "Recent.dawproject";
	app.call("track.add", {{"type", "audio"}});
	app.call("project.save", {{"path", utf8(file)}});
	app.call("track.add", {{"type", "audio"}});
	app.call("project.saveTemplate", {{"name", "Two Tracks"}});
	app.call("project.new");

	// File > New Project opens it; a template selected and Create.
	fileMenu(app, "file.new");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#start-templates listitem").size() == 1; }));
	CHECK(elements(app, "#start-templates listitem")[0].at("text") == "Two Tracks");
	CHECK(elements(app, "#start-recent listitem")[0].at("text") == "Recent");
	click(app, "#start-templates listitem");
	click(app, "#create-template");
	answer(app, {dir.path() / "From Template"}); // the project folder
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").size() == 2; }));
	CHECK(location(app).is_null());
	CHECK(!shown(app, "#start-screen"));

	// A double click on a recent project opens it, after asking about the unsaved changes.
	app.call("track.add", {{"type", "audio"}});
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return elements(app, "#start-recent listitem").size() == 1; }));
	click(app, "#start-recent listitem", 2);
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app, &file] { return location(app) == utf8(fs::absolute(file)); }));
	CHECK(app.call("project.get").at("tracks").size() == 1);

	app.appUi().openStartScreen();
	click(app, "#create-empty");
	answer(app, {dir.path() / "Empty"});
	REQUIRE(app.waitUntil([&app] { return location(app).is_null(); }));
	CHECK(app.call("project.get").at("tracks").empty());

	app.appUi().openStartScreen();
	click(app, "#open-other");
	CHECK(answer(app, {}).kind == gnubase::ui::FileDialogKind::Open);

	// Named as the engine names them, after the whole name of a file without the extension (#798).
	app.call("project.save", {{"path", utf8(dir.path() / "Mix v2.1")}});
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return elements(app, "#start-recent listitem").size() == 2; }));
	CHECK(elements(app, "#start-recent listitem")[0].at("text") == "Mix v2.1");
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("Open Last Project on Startup opens the last project or shows the start screen", "[ui]")
{
	SECTION("off by default, the start screen shows")
	{
		test::UiApp app({900, 640});
		const test::TempDir dir;
		app.call("project.save", {{"path", utf8(dir.path() / "Saved.dawproject")}});
		CHECK(app.call("settings.get", {{"key", "project.openLastProjectOnStartup"}}).at("value") == false);
		app.restart();
		app.appUi().openStartup();
		REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
		CHECK(location(app).is_null());
	}

	SECTION("on, the most recent project opens without the start screen")
	{
		test::UiApp app({900, 640});
		const test::TempDir dir;
		const fs::path saved = dir.path() / "Saved.dawproject";
		app.call("project.save", {{"path", utf8(saved)}});
		app.call("settings.set", {{"key", "project.openLastProjectOnStartup"}, {"value", true}});
		app.restart();
		app.appUi().openStartup();
		REQUIRE(app.waitUntil([&app, &saved] { return location(app) == utf8(fs::absolute(saved)); }));
		app.shell().step(std::chrono::milliseconds(0));
		CHECK(!shown(app, "#start-screen"));
	}

	SECTION("on, the start screen shows when the last project's file is gone")
	{
		test::UiApp app({900, 640});
		const test::TempDir dir;
		const fs::path older = dir.path() / "Older.dawproject";
		const fs::path gone = dir.path() / "Gone.dawproject";
		app.call("project.save", {{"path", utf8(older)}});
		app.call("project.save", {{"path", utf8(gone)}});
		REQUIRE(fs::remove(gone));
		app.call("settings.set", {{"key", "project.openLastProjectOnStartup"}, {"value", true}});
		app.restart();
		app.appUi().openStartup();
		REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
		CHECK(location(app).is_null());
	}

	SECTION("on, the start screen shows without a recent project")
	{
		test::UiApp app({900, 640});
		app.call("settings.set", {{"key", "project.openLastProjectOnStartup"}, {"value", true}});
		app.restart();
		app.appUi().openStartup();
		REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
		CHECK(location(app).is_null());
	}
}

TEST_CASE("Run Setup on Create New Project opens the project setup after creating a new project", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	app.call("settings.set", {{"key", "hub.useDefaultLocation"}, {"value", true}});
	app.call("settings.set", {{"key", "hub.defaultLocation"}, {"value", utf8(dir.path())}});
	app.call("track.add", {{"type", "audio"}});
	app.call("project.saveTemplate", {{"name", "One Track"}});
	app.call("project.new");

	// Off, the default: Create Empty Project makes the project without Project Setup.
	CHECK(app.call("settings.get", {{"key", "project.runSetupOnCreateNewProject"}}).at("value") == false);
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return elements(app, "#start-templates listitem").size() == 1; }));
	click(app, "#create-empty");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").empty(); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!shown(app, "#project-setup"));
	CHECK(location(app).is_null());

	// On: Create Empty Project opens Project Setup for the new project; Cancel leaves the new project in place.
	app.call("settings.set", {{"key", "project.runSetupOnCreateNewProject"}, {"value", true}});
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return elements(app, "#start-templates listitem").size() == 1; }));
	click(app, "#create-empty");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-setup"); }));
	CHECK(app.call("project.get").at("tracks").empty());
	click(app, "#setup-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-setup"); }));
	CHECK(app.call("project.get").at("tracks").empty());
	CHECK(location(app).is_null());

	// A template opens it too, and Cancel keeps the template's tracks.
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return elements(app, "#start-templates listitem").size() == 1; }));
	click(app, "#start-templates listitem");
	click(app, "#create-template");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-setup"); }));
	CHECK(app.call("project.get").at("tracks").size() == 1);
	click(app, "#setup-cancel");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-setup"); }));
	CHECK(app.call("project.get").at("tracks").size() == 1);

	// A project made through the engine API, and opening an existing project, don't open it.
	app.call("project.new");
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!shown(app, "#project-setup"));
	app.call("project.save", {{"path", utf8(dir.path() / "Saved.dawproject")}});
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#start-recent listitem").empty(); }));
	click(app, "#start-recent listitem", 2);
	REQUIRE(app.waitUntil([&app, &dir] { return location(app) == utf8(dir.path() / "Saved.dawproject"); }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!shown(app, "#project-setup"));
}

TEST_CASE("the start screen's context menus remove recent projects and rename and delete templates", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	app.call("project.save", {{"path", utf8(dir.path() / "First.dawproject")}});
	app.call("project.save", {{"path", utf8(dir.path() / "Second.dawproject")}});
	app.call("project.saveTemplate", {{"name", "Band"}});
	app.call("project.saveTemplate", {{"name", "Duo"}});
	const auto rightClick = [&app](const std::string& selector)
	{
		REQUIRE(app.waitUntil([&app, &selector] { return shown(app, selector); }));
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, gnubase::ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto texts = [&app](const std::string& selector)
	{
		std::vector<std::string> found;
		for (const Json& element : elements(app, selector))
			found.push_back(element.at("text").get<std::string>());
		return found;
	};

	// A right click selects the row under the mouse, and the menu acts on it; the start screen shows the rest.
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return elements(app, "#start-recent listitem").size() == 2; }));
	rightClick("#start-recent listitem[value=1]");
	CHECK(!disabled(app, "#forget-recent"));
	click(app, "#forget-recent");
	REQUIRE(app.waitUntil([&texts] { return texts("#start-recent listitem") == std::vector<std::string>{"Second"}; }));
	CHECK(app.call("project.recent").at("projects").size() == 1);

	// Clear List needs no row; the ones for a row are disabled without one.
	rightClick("#start-recent");
	CHECK(disabled(app, "#forget-recent"));
	click(app, "#clear-recent");
	REQUIRE(app.waitUntil([&app] { return app.call("project.recent").at("projects").empty(); }));
	REQUIRE(app.waitUntil([&app] { return elements(app, "#start-templates listitem").size() == 2; }));
	CHECK(elements(app, "#start-recent listitem").empty());

	// Rename asks for the name, which starts as the template's.
	rightClick("#start-templates listitem[value=0]");
	click(app, "#rename-template");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#template-name"); }));
	CHECK(elements(app, "#template-name").at(0).at("attributes").at("value") == "Band");
	CHECK(elements(app, "#template-name").at(0).at("attributes").value("title", "") == "Template Name");
	CHECK(elements(app, "#template-name").at(0).at("attributes").value("help", "") ==
		app.appUi().strings().text("help.dialog.rename.name"));
	CHECK(elements(app, "#save-template-ok").at(0).at("attributes").value("help", "") ==
		app.appUi().strings().text("help.dialog.rename.ok"));
	CHECK(elements(app, "#save-template-ok").at(0).at("attributes").value("help", "") !=
		app.appUi().strings().text("help.dialog.saveTemplate.ok"));
	CHECK(elements(app, "#save-template-cancel").at(0).at("attributes").value("help", "") ==
		app.appUi().strings().text("help.dialog.rename.cancel"));
	app.ui().text(std::nullopt, "Big Band");
	click(app, "#save-template-dialog button.primary");
	REQUIRE(app.waitUntil(
		[&texts] { return texts("#start-templates listitem") == std::vector<std::string>{"Big Band", "Duo"}; }));

	// A name another template has is an error, which shows before the start screen opens again.
	rightClick("#start-templates listitem[value=0]");
	click(app, "#rename-template");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#template-name"); }));
	app.ui().text(std::nullopt, "Duo");
	click(app, "#save-template-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK_THAT(errorMessage(app), ContainsSubstring("already"));
	CHECK(!shown(app, "#start-screen"));
	closeError(app);
	REQUIRE(app.waitUntil(
		[&texts] { return texts("#start-templates listitem") == std::vector<std::string>{"Big Band", "Duo"}; }));

	// Delete asks first: Cancel keeps the template, Delete deletes it.
	rightClick("#start-templates listitem[value=1]");
	click(app, "#delete-template");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#delete-template-dialog"); }));
	CHECK(elements(app, "#delete-template-confirm").at(0).at("attributes").value("help", "") ==
		app.appUi().strings().text("help.dialog.deleteTemplate.delete"));
	CHECK_THAT(elements(app, "#delete-template-confirm").at(0).at("attributes").value("help", ""),
		ContainsSubstring("project file"));
	click(app, "#delete-template-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#start-templates listitem").size() == 2; }));
	rightClick("#start-templates listitem[value=1]");
	click(app, "#delete-template");
	click(app, "#delete-template-confirm");
	REQUIRE(
		app.waitUntil([&texts] { return texts("#start-templates listitem") == std::vector<std::string>{"Big Band"}; }));
	CHECK(app.call("project.templates").at("templates").size() == 1);
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("creating a project asks for its folder, or takes the hub's default location, and Save proposes it", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	app.call("track.add", {{"type", "audio"}});
	app.call("project.saveTemplate", {{"name", "One Track"}});
	const auto savedIn = [&app](const fs::path& file)
	{
		fileMenu(app, "file.save");
		const gnubase::ui::FileDialog save = answer(app, {});
		CHECK(save.kind == gnubase::ui::FileDialogKind::Save);
		CHECK(save.location == file);
	};

	// Without Use Default Location, Create Empty Project asks for the project folder (reference manual p. 120), and
	// Save proposes a file named after it in it. Cancel goes back to the start screen and creates nothing.
	app.call("project.save", {{"path", utf8(dir.path() / "Before.dawproject")}});
	app.appUi().openStartScreen();
	click(app, "#create-empty");
	const gnubase::ui::FileDialog folder = answer(app, {});
	CHECK(folder.kind == gnubase::ui::FileDialogKind::Folder);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	CHECK(app.call("project.get").at("tracks").size() == 1);
	click(app, "#create-empty");
	answer(app, {dir.path() / "Song"});
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").empty(); }));
	CHECK(fs::is_directory(dir.path() / "Song"));
	savedIn(dir.path() / "Song" / "Song.dawproject");

	// With it, the project goes into the Project Folder Name in the Default Location without asking, Untitled
	// without a name; a template's project too.
	app.call("settings.set", {{"key", "hub.useDefaultLocation"}, {"value", true}});
	app.call("settings.set", {{"key", "hub.defaultLocation"}, {"value", utf8(dir.path())}});
	app.appUi().openStartScreen();
	click(app, "#start-templates listitem");
	click(app, "#create-template");
	REQUIRE(app.waitUntil([&app] { return app.call("project.get").at("tracks").size() == 1; }));
	CHECK(app.shell().fileDialogs().empty());
	savedIn(dir.path() / "Untitled" / "Untitled.dawproject");

	// A project made otherwise, such as through MCP or Lua, has no folder: Save proposes Untitled.
	app.call("project.new");
	savedIn("Untitled.dawproject");

	// A project folder that can't be made, such as one under a file, shows the error and leaves the project as it was.
	app.call("settings.set", {{"key", "hub.defaultLocation"}, {"value", utf8(dir.path() / "Before.dawproject")}});
	app.call("track.add", {{"type", "audio"}});
	app.call("project.save", {{"path", utf8(dir.path() / "After.dawproject")}});
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return !elements(app, "#start-recent listitem").empty(); }));
	click(app, "#create-empty");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK_THAT(elements(app, "#project-error-message").at(0).at("text").get<std::string>(),
		ContainsSubstring("can't be made"));
	CHECK(app.call("project.get").at("tracks").size() == 1);
	CHECK(fs::is_regular_file(dir.path() / "Before.dawproject"));
	click(app, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-error-dialog"); }));
}

TEST_CASE("discarding a project that was never saved asks whether to delete or keep the files made for it", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	test::writeWav(dir.path() / "take.wav", {std::vector<float>(480, 0.5F), 1, 48000});
	const fs::path copy = dir.path() / "Song" / "Audio" / "take.wav";
	const auto closeWithFile = [&]
	{
		app.call("project.new", {{"folder", utf8(dir.path() / "Song")}});
		app.call("media.add", {{"path", utf8(dir.path() / "take.wav")}, {"copy", true}});
		REQUIRE(app.waitUntil([&] { return app.call("project.newFiles").at("files") == Json::array({utf8(copy)}); }));
		fileMenu(app, "file.close");
		REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
		CHECK(elements(app, "#discard-changes").at(0).at("attributes").value("help", "") ==
			"Goes on and loses the changes that aren't saved.");
		click(app, "#discard-changes");
		REQUIRE(app.waitUntil([&app] { return shown(app, "#revert-files-dialog"); }));
		CHECK(elements(app, "#revert-files-list").at(0).at("text") == "take.wav");
		CHECK(elements(app, "#revert-files-dialog button[result=cancel]").at(0).at("attributes").value("help", "") ==
			"Keeps the project as it is.");
	};
	const auto closed = [&app]
	{ return shown(app, "#start-screen") && app.call("project.location").at("folder").is_null(); };

	closeWithFile();
	click(app, "#revert-files-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#revert-files-dialog"); }));
	CHECK(app.call("project.get").at("media").size() == 1);
	CHECK(fs::exists(copy));

	fs::remove(copy);
	closeWithFile();
	click(app, "#revert-files-dialog button[result=keep]");
	REQUIRE(app.waitUntil(closed));
	CHECK(fs::exists(copy));
	click(app, "#start-screen button[result=cancel]");
	fs::remove(copy);

	closeWithFile();
	click(app, "#revert-files-dialog button[result=delete]");
	REQUIRE(app.waitUntil(closed));
	CHECK(!fs::exists(copy));
	CHECK(fs::exists(dir.path() / "take.wav"));
	click(app, "#start-screen button[result=cancel]");

	// Once it was saved, its new files stay without a question, as those of a project that was opened.
	app.call("project.new", {{"folder", utf8(dir.path() / "Song")}});
	app.call("project.save", {{"path", utf8(dir.path() / "Song" / "Song.dawproject")}, {"embedMedia", false}});
	app.call("media.add", {{"path", utf8(dir.path() / "take.wav")}, {"copy", true}});
	REQUIRE(app.waitUntil([&] { return app.call("project.newFiles").at("files") == Json::array({utf8(copy)}); }));
	fileMenu(app, "file.close");
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil(closed));
	CHECK(!shown(app, "#revert-files-dialog"));
	CHECK(fs::exists(copy));
}

TEST_CASE("a file that can't be deleted with a discarded project shows before anything else goes on", "[ui]")
{
#ifndef _WIN32
	if (geteuid() == 0)
		SKIP("root deletes files in read-only folders");
#endif
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	test::writeWav(dir.path() / "take.wav", {std::vector<float>(480, 0.5F), 1, 48000});
	const fs::path copy = dir.path() / "Song" / "Audio" / "take.wav";
	app.call("project.new", {{"folder", utf8(dir.path() / "Song")}});
	app.call("media.add", {{"path", utf8(dir.path() / "take.wav")}, {"copy", true}});
	REQUIRE(app.waitUntil([&] { return app.call("project.newFiles").at("files") == Json::array({utf8(copy)}); }));
	// The empty project between keeps the busses, whose ports the device doesn't have: Missing Ports doesn't ask yet.
	app.call("audio.setDevice", {{"inputChannels", 2}, {"outputChannels", 2}});
	// The new project and the new device make the app look for missing ports: it has to be done before there are some.
	settle(app);
	REQUIRE(app.waitUntil([&app] { return app.appUi().binding().waiting("audio.ports") == 0; }));
	const Json busses = app.call("project.get").at("busses");
	REQUIRE(!busses.empty());
	app.call("bus.set", {{"bus", busses.at(0).at("id")}, {"ports", {"Studio 1", "Studio 2"}}});
	fileMenu(app, "file.close");
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#revert-files-dialog"); }));
	// Windows doesn't delete a file that is open, the others none in a read-only folder.
	const std::ifstream open(copy);
#ifndef _WIN32
	fs::permissions(copy.parent_path(), fs::perms::owner_read | fs::perms::owner_exec);
#endif
	click(app, "#revert-files-dialog button[result=delete]");
	const bool told = app.waitUntil([&app] { return shown(app, "#project-error-dialog"); });
#ifndef _WIN32
	fs::permissions(copy.parent_path(), fs::perms::owner_all); // before a check can end the test
#endif
	REQUIRE(told);
	CHECK_THAT(errorMessage(app), ContainsSubstring("take.wav"));
	settle(app);
	CHECK(!shown(app, "#start-screen"));
	CHECK(!shown(app, "#missing-ports-dialog"));
	closeError(app);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	CHECK(fs::exists(copy));
	settle(app);
	CHECK(!shown(app, "#missing-ports-dialog"));
	click(app, "#start-screen button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#missing-ports-dialog"); }));
}

TEST_CASE("a save without the media says so if the file it replaces had the last copy of a missing one", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const std::string song = utf8(dir.path() / "Song.dawproject");
	test::writeWav(dir.path() / "take.wav", {std::vector<float>(480, 0.5F), 1, 48000});
	app.call("media.add", {{"path", utf8(dir.path() / "take.wav")}});
	app.call("project.save", {{"path", song}});
	fs::remove(dir.path() / "take.wav");
	fileMenu(app, "file.save");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK_THAT(
		elements(app, "#project-error-message").at(0).at("text").get<std::string>(), ContainsSubstring("take.wav"));
	click(app, "#project-error-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#project-error-dialog"); }));
	// The next save loses nothing.
	app.call("track.add", {{"type", "audio"}});
	fileMenu(app, "file.save");
	REQUIRE(app.waitUntil([&app] { return !app.call("project.revision").at("modified").get<bool>(); }));
	settle(app);
	CHECK(!shown(app, "#project-error-dialog"));
}

TEST_CASE("Save right after a new or opened project goes by the file that comes with its reset", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	app.call("project.save", {{"path", utf8(file)}});
	app.shell().step(std::chrono::milliseconds(0)); // the UI takes project.saved
	// File > Save as the UI takes the reset, before any query it sent for it could have answered.
	const gnubase::ui::Subscription saveOnReset = app.appUi().binding().on(
		"project.reset", [&app](const Event&) { app.keys().run("file.save", Json::object(), app.main(), nullptr); });

	// A new project has no file, also after one that had: Save asks for one, rather than sending project.save without
	// a path, which the engine refuses.
	app.call("project.new");
	const gnubase::ui::FileDialog save = answer(app, {});
	CHECK(save.kind == gnubase::ui::FileDialogKind::Save);
	CHECK(save.location == "Untitled.dawproject");

	// An opened project has its file, also after one that had none: Save saves to it without asking.
	int saves = 0;
	const gnubase::ui::Subscription counting = app.appUi().binding().onResult("project.save",
		[&saves](const Result& result)
		{
			if (result.ok())
				++saves;
		});
	app.call("project.load", {{"path", utf8(file)}});
	REQUIRE(app.waitUntil([&saves] { return saves == 1; }));
	CHECK(app.shell().fileDialogs().empty());
	CHECK(!shown(app, "#project-error-dialog"));
}

TEST_CASE("the Hub Settings dialog and the start screen's Project Location set the hub's settings", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const auto setting = [&app](const char* key) { return app.call("settings.get", {{"key", key}}).at("value"); };
	const auto type = [&app](const std::string& selector, const std::string& text)
	{
		click(app, selector);
		app.ui().key(std::nullopt, "Mod+A");
		app.ui().text(std::nullopt, text);
	};
	const auto folderName = [&app] { return elements(app, "#hub-folder-name").at(0).value("value", std::string()); };
	app.call("project.save", {{"path", utf8(dir.path() / "Recent.dawproject")}});
	app.call("settings.set", {{"key", "hub.projectFolderName"}, {"value", "Before"}});

	// The start screen hides the Project Location fields while Show Project Location is off. Hub Settings opens from
	// it with the settings, which OK sets; Browse... asks for the Default Location. The start screen opens again.
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return elements(app, "#start-recent listitem").size() == 1; }));
	CHECK(!shown(app, "#start-location"));
	click(app, "#hub-settings");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#hub-settings-dialog"); }));
	REQUIRE(app.waitUntil([&] { return folderName() == "Before"; })); // the settings show, so clicks stay
	CHECK(!shown(app, "#start-screen"));
	click(app, "#hub-use-default");
	click(app, "#hub-browse");
	const gnubase::ui::FileDialog browse = answer(app, {dir.path()});
	CHECK(browse.kind == gnubase::ui::FileDialogKind::Folder);
	REQUIRE(app.waitUntil([&app, &dir]
		{ return elements(app, "#hub-default-location").at(0).value("value", std::string()) == utf8(dir.path()); }));
	type("#hub-folder-name", "Sessions");
	click(app, "#hub-show-paths");
	click(app, "#hub-show-location");
	click(app, "#hub-open-when-closing"); // on by default
	click(app, "#hub-settings-ok");
	REQUIRE(app.waitUntil([&app] { return elements(app, "#start-recent listitem").size() == 1; }));
	CHECK(setting("hub.useDefaultLocation") == true);
	CHECK(setting("hub.defaultLocation") == utf8(dir.path()));
	CHECK(setting("hub.projectFolderName") == "Sessions");
	CHECK(setting("hub.showFilePaths") == true);
	CHECK(setting("hub.showProjectLocation") == true);
	CHECK(setting("hub.openWhenClosingProjects") == false);

	// Display File Paths shows the recent project's file under its name; Show Project Location the location's fields,
	// which closing the start screen sets before it acts.
	CHECK_THAT(elements(app, "#start-recent listitem").at(0).at("text").get<std::string>(),
		ContainsSubstring("Recent.dawproject"));
	CHECK(shown(app, "#start-location"));
	CHECK(elements(app, "#hub-folder-name").at(0).value("value", std::string()) == "Sessions");
	type("#hub-folder-name", "Live");
	click(app, "#create-empty");
	REQUIRE(app.waitUntil([&dir] { return fs::is_directory(dir.path() / "Live"); }));
	CHECK(setting("hub.projectFolderName") == "Live");
	CHECK(app.shell().fileDialogs().empty());

	// Cancel keeps the settings as they were.
	app.appUi().openStartScreen();
	click(app, "#hub-settings");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#hub-settings-dialog"); }));
	click(app, "#hub-show-location");
	click(app, "#hub-settings-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	CHECK(setting("hub.showProjectLocation") == true);
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("Hub Settings adds, removes and moves user locations, and the start screen opens, renames and deletes their "
		  "projects",
	"[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	std::vector<fs::path> revealed;
	app.appUi().revealWith([&revealed](const fs::path& file) { revealed.push_back(file); });
	const test::TempDir dir;
	const fs::path a = dir.path() / "A";
	const fs::path b = dir.path() / "B";
	const fs::path c = dir.path() / "C";
	for (const fs::path& folder : {a, b / "Take", c})
		fs::create_directories(folder);
	const fs::path take = b / "Take" / "Take.dawproject";
	app.call("track.add", {{"type", "audio"}});
	app.call("project.save", {{"path", utf8(take)}});
	app.call("project.saveTemplate", {{"name", "Band"}});
	app.call("project.new");
	app.call("settings.set", {{"key", "hub.userLocations"}, {"value", Json::array({utf8(c)})}});
	const auto texts = [&app](const std::string& selector)
	{
		std::vector<std::string> found;
		for (const Json& element : elements(app, selector))
			found.push_back(element.at("text").get<std::string>());
		return found;
	};
	const auto rows = [&texts] { return texts("#hub-lists listitem"); };
	const auto locations = [&rows]
	{
		std::vector<std::string> found = rows();
		// Without the two fixed lists, Project Templates and Recent Projects; none are there until the dialog shows
		// them.
		found.erase(
			found.begin(), std::next(found.begin(), static_cast<std::ptrdiff_t>(std::min<size_t>(found.size(), 2))));
		return found;
	};
	const auto rightClick = [&app](const std::string& selector)
	{
		REQUIRE(app.waitUntil([&app, &selector] { return shown(app, selector); }));
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, gnubase::ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};

	// Add User Location asks for a folder and selects it; Move Up and Move Down move the selected row of the lists of
	// the Projects page, Remove User Location takes the selected user location away (reference manual pp. 124-125).
	app.appUi().openStartScreen();
	click(app, "#hub-settings");
	REQUIRE(app.waitUntil([&] { return locations() == std::vector<std::string>{utf8(c)}; }));
	for (const fs::path& folder : {a, b, a}) // one that is there already stays once
	{
		click(app, "#hub-add-location");
		CHECK(answer(app, {folder}).kind == gnubase::ui::FileDialogKind::Folder);
	}
	REQUIRE(app.waitUntil([&] { return locations() == std::vector<std::string>{utf8(c), utf8(a), utf8(b)}; }));
	click(app, "#hub-lists listitem[value=2]"); // the first user location
	click(app, "#hub-move-down");
	click(app, "#hub-move-down");
	click(app, "#hub-move-down"); // at the end already
	CHECK(locations() == std::vector<std::string>{utf8(a), utf8(b), utf8(c)});
	click(app, "#hub-move-up");
	CHECK(locations() == std::vector<std::string>{utf8(a), utf8(c), utf8(b)});
	click(app, "#hub-remove-location");
	CHECK(locations() == std::vector<std::string>{utf8(a), utf8(b)});
	click(app, "#hub-settings-ok");
	REQUIRE(
		app.waitUntil([&texts] { return texts("#start-location-1 listitem") == std::vector<std::string>{"Take"}; }));
	CHECK(app.call("settings.get", {{"key", "hub.userLocations"}}).at("value") == Json::array({utf8(a), utf8(b)}));
	CHECK(app.call("settings.get", {{"key", "hub.projectsPageOrder"}}).at("value") ==
		Json::array({"templates", "recent", utf8(a), utf8(b)}));

	// Show in File Explorer shows the file of a project or template in its folder, and the start screen stays open.
	rightClick("#start-location-1 listitem");
	click(app, "#reveal-location");
	rightClick("#start-recent listitem[value=0]");
	click(app, "#reveal-recent");
	rightClick("#start-templates listitem");
	click(app, "#reveal-template");
	const fs::path band = fs::u8path(app.call("project.templates").at("templates").at(0).at("file").get<std::string>());
	REQUIRE(app.waitUntil([&revealed] { return revealed.size() == 3; }));
	CHECK(revealed == std::vector<fs::path>{take, take, band});
	CHECK(shown(app, "#start-screen"));

	// A double click opens a project of the user locations.
	click(app, "#start-location-1 listitem", 2);
	REQUIRE(app.waitUntil([&app, &take] { return location(app) == utf8(fs::absolute(take)); }));
	CHECK(!shown(app, "#start-screen"));

	// Rename... and Delete... in the menus of the user locations and the recent projects act on the project's file,
	// and the start screen opens again with the lists as they are then.
	app.call("project.new");
	app.appUi().openStartScreen();
	rightClick("#start-location-1 listitem");
	click(app, "#rename-location");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#template-name"); }));
	CHECK(elements(app, "#template-name").at(0).at("attributes").at("value") == "Take");
	CHECK(texts("#template-name-label") == std::vector<std::string>{"Project Name"});
	CHECK(elements(app, "#template-name").at(0).at("attributes").value("title", "") == "Project Name");
	CHECK(elements(app, "#template-name").at(0).at("attributes").value("help", "") ==
		app.appUi().strings().text("help.dialog.rename.name"));
	CHECK(elements(app, "#save-template-ok").at(0).at("attributes").value("help", "") ==
		app.appUi().strings().text("help.dialog.rename.ok"));
	CHECK(!shown(app, "#template-description")); // only Save as Template gives a description
	app.ui().text(std::nullopt, "Live");
	click(app, "#save-template-dialog button.primary");
	REQUIRE(
		app.waitUntil([&texts] { return texts("#start-location-1 listitem") == std::vector<std::string>{"Live"}; }));
	CHECK(fs::is_regular_file(b / "Take" / "Live.dawproject"));
	CHECK(texts("#start-recent listitem").at(0) == "Live");
	rightClick("#start-recent listitem[value=0]");
	click(app, "#delete-recent");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#delete-template-dialog"); }));
	CHECK(elements(app, "#delete-template-confirm").at(0).at("attributes").value("help", "") ==
		app.appUi().strings().text("help.dialog.deleteTemplate.delete"));
	CHECK(elements(app, "#delete-template-dialog button[result=cancel]").at(0).at("attributes").value("help", "") ==
		app.appUi().strings().text("help.dialog.deleteTemplate.cancel"));
	click(app, "#delete-template-confirm");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	REQUIRE(app.waitUntil([&texts] { return texts("#start-location-1 listitem").empty(); }));
	CHECK(!fs::exists(b / "Take" / "Live.dawproject"));
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("Hub Settings moves the lists of the Projects page, and the start screen shows them in that order", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	for (const char* name : {"A", "B", "Gone"})
		app.call("project.save", {{"path", utf8(dir.path() / (std::string(name) + ".dawproject"))}});
	for (const char* name : {"Band", "Duo"})
		app.call("project.saveTemplate", {{"name", name}});
	app.call("project.new");
	fs::remove(
		dir.path() / "Gone.dawproject"); // a recent project whose file is gone isn't listed, as on the start screen
	const fs::path first = dir.path() / "First";
	const fs::path second = dir.path() / "Second";
	for (const fs::path& folder : {first, second})
		fs::create_directories(folder);
	std::ofstream(second / "Old.dawproject") << "x";
	app.call("settings.set", {{"key", "hub.userLocations"}, {"value", Json::array({utf8(first)})}});
	const auto texts = [&app](const std::string& selector)
	{
		std::vector<std::string> found;
		for (const Json& element : elements(app, selector))
			found.push_back(element.at("text").get<std::string>());
		return found;
	};
	using Names = std::vector<std::string>;

	// Move Up and Move Down act on the selected row of the list of the Projects page's lists, which Add User Location
	// adds a user location to and selects (reference manual pp. 124-125); Remove User Location only acts on a user
	// location.
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil(
		[&texts, &first] { return texts("#start-columns .column h2") == Names{"Templates", "Recent", utf8(first)}; }));
	click(app, "#hub-settings");
	REQUIRE(app.waitUntil([&texts, &first]
		{ return texts("#hub-lists listitem") == Names{"Project Templates", "Recent Projects", utf8(first)}; }));
	click(app, "#hub-lists listitem[value=1]"); // Recent Projects
	click(app, "#hub-move-up");
	CHECK(texts("#hub-lists listitem") == Names{"Recent Projects", "Project Templates", utf8(first)});
	click(app, "#hub-move-up"); // at the top already
	CHECK(texts("#hub-lists listitem") == Names{"Recent Projects", "Project Templates", utf8(first)});
	click(app, "#hub-lists listitem[value=1]"); // Project Templates
	click(app, "#hub-remove-location");         // only for a user location
	CHECK(texts("#hub-lists listitem") == Names{"Recent Projects", "Project Templates", utf8(first)});
	click(app, "#hub-lists listitem[value=2]"); // the user location
	click(app, "#hub-move-down");               // at the end already
	click(app, "#hub-move-up");
	CHECK(texts("#hub-lists listitem") == Names{"Recent Projects", utf8(first), "Project Templates"});
	click(app, "#hub-add-location");
	CHECK(answer(app, {second}).kind == gnubase::ui::FileDialogKind::Folder);
	REQUIRE(app.waitUntil(
		[&texts, &first, &second]
		{
			return texts("#hub-lists listitem") ==
				Names{"Recent Projects", utf8(first), "Project Templates", utf8(second)};
		}));
	click(app, "#hub-lists listitem[value=3]"); // the added location, selected already; move it up
	click(app, "#hub-move-up");
	CHECK(texts("#hub-lists listitem") == Names{"Recent Projects", utf8(first), utf8(second), "Project Templates"});

	// OK keeps the order of the Projects page's lists, which the start screen then shows: its columns in that order,
	// each user location with its own list.
	click(app, "#hub-settings-ok");
	REQUIRE(app.waitUntil([&texts, &first, &second]
		{ return texts("#start-columns .column h2") == Names{"Recent", utf8(first), utf8(second), "Templates"}; }));
	CHECK(texts("#start-recent listitem") == Names{"B", "A"});
	CHECK(texts("#start-templates listitem") == Names{"Band", "Duo"});
	CHECK(texts("#start-location-0 listitem").empty());
	CHECK(texts("#start-location-1 listitem") == Names{"Old"});
	CHECK(app.call("settings.get", {{"key", "hub.projectsPageOrder"}}).at("value") ==
		Json::array({"recent", utf8(first), utf8(second), "templates"}));
	CHECK(app.call("settings.get", {{"key", "hub.userLocations"}}).at("value") ==
		Json::array({utf8(first), utf8(second)}));
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("the Hub Settings dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1000, 700}, true);
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path location = dir.path() / "Songs";
	fs::create_directories(location);
	app.call("project.save", {{"path", utf8(dir.path() / "Recent.dawproject")}});
	app.call("project.saveTemplate", {{"name", "Band"}});
	app.call("project.new");
	app.call("settings.set", {{"key", "hub.userLocations"}, {"value", Json::array({utf8(location)})}});
	const auto audit = [&app]
	{
		const Json found = app.ui().dom(std::nullopt, "#hub-settings-dialog", 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(found[0].dump());
		CHECK(test::translatedTree(found[0]));
		bool foundDocument = false;
		const Json allWindows = app.ui().windows();
		for (const Json& window : allWindows.at("windows"))
			for (const Json& document : window.at("documents"))
				if (fs::u8path(document.at("source").get<std::string>()).filename() == "hub-settings.rml")
				{
					CHECK(test::translated(document.at("title").get<std::string>()));
					foundDocument = true;
				}
		CHECK(foundDocument);
	};
	app.appUi().openStartScreen();
	click(app, "#hub-settings");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#hub-settings-dialog"); }));
	REQUIRE(app.waitUntil([&app] { return elements(app, "#hub-lists listitem").size() == 3; }));
	audit();

	// Browse... and Add User Location... open folder dialogs whose titles are translated too.
	click(app, "#hub-browse");
	CHECK(test::translated(answer(app, {location}).title));
	click(app, "#hub-add-location");
	CHECK(test::translated(answer(app, {dir.path() / "More"}).title));
	REQUIRE(app.waitUntil([&app] { return elements(app, "#hub-lists listitem").size() == 4; }));
	audit();
	click(app, "#hub-settings-dialog button[result=cancel]");
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("Save as Template gives templates a description and a category, and the start screen's Sorting Options sort "
		  "its lists and filter the templates by category",
	"[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const auto texts = [&app](const std::string& selector)
	{
		std::vector<std::string> found;
		for (const Json& element : elements(app, selector))
			found.push_back(element.at("text").get<std::string>());
		return found;
	};
	using Names = std::vector<std::string>;

	// Save as Template's Description and Category: the Content Summary and Template Category attributes (reference
	// manual p. 127).
	fileMenu(app, "file.saveTemplate");
	click(app, "#template-name");
	app.ui().text(std::nullopt, "Strings");
	click(app, "#template-description");
	app.ui().text(std::nullopt, "Four sections");
	choose(app, "#template-category", "scoring");
	click(app, "#save-template-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return app.call("project.templates").at("templates").size() == 1; }));
	const Json strings = app.call("project.templates").at("templates").at(0);
	CHECK(strings.at("description") == "Four sections");
	CHECK(strings.at("category") == "scoring");
	app.call("project.saveTemplate", {{"name", "Band"}, {"category", "recording"}});
	app.call("project.saveTemplate", {{"name", "album"}});
	const fs::path folder = fs::u8path(strings.at("file").get<std::string>()).parent_path();
	for (const auto& [name, hours] : {std::pair{"album", 2}, std::pair{"Strings", 1}})
	{
		const fs::path file = folder / (std::string(name) + ".dawproject");
		fs::last_write_time(file, fs::last_write_time(file) - std::chrono::hours(hours));
	}
	for (const char* name : {"Alpha", "Zulu"})
		app.call("project.save", {{"path", utf8(dir.path() / (std::string(name) + ".dawproject"))}});
	app.call("project.new");
	// A user location, whose list's Sorting Options are kept in hub.sorting under its path.
	const fs::path songs = dir.path() / "Songs";
	fs::create_directories(songs);
	for (const char* name : {"Beta", "Older"})
		std::ofstream(songs / (std::string(name) + ".dawproject")) << "x";
	fs::last_write_time(
		songs / "Beta.dawproject", fs::last_write_time(songs / "Beta.dawproject") - std::chrono::hours(1));
	app.call("settings.set", {{"key", "hub.userLocations"}, {"value", Json::array({utf8(songs)})}});
	// The text of the row that a list selects, which is the listview's value; empty for none.
	const auto selectedRow = [&app, &texts](const std::string& list)
	{
		const std::string value = elements(app, list).at(0).value("attributes", Json::object()).value("value", "");
		return value.empty() ? std::string() : texts(list + " listitem[value=" + value + "]").at(0);
	};

	// By default the templates by name, whatever its case, after their category's icon, and the recent projects by
	// when they were opened (reference manual pp. 122-123).
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&texts] { return texts("#start-templates listitem").size() == 3; }));
	CHECK(texts("#start-templates listitem") == Names{"album", "Band", "Strings"});
	const Json icons = elements(app, "#start-templates svg.template-category");
	REQUIRE(icons.size() == 2);
	CHECK(icons.at(0).at("attributes").at("category") == "recording");
	CHECK(icons.at(0).at("attributes").at("src") == "../icons/template-recording.svg");
	CHECK(icons.at(1).at("attributes").at("category") == "scoring");
	CHECK(texts("#start-recent listitem") == Names{"Zulu", "Alpha"});
	CHECK(texts("#start-location-0 listitem") == Names{"Beta", "Older"});

	// Each list's Sorting Options, kept in the user setting hub.sorting, and the templates' category filter, kept in
	// hub.templateCategory. The selected row stays on its template while the list is sorted and filtered again.
	click(app, "#start-templates listitem[value=2]");
	CHECK(selectedRow("#start-templates") == "Strings");
	choose(app, "#start-templates-sorting", "date");
	CHECK(texts("#start-templates listitem") == Names{"Band", "Strings", "album"});
	CHECK(selectedRow("#start-templates") == "Strings");
	choose(app, "#start-recent-sorting", "name");
	CHECK(texts("#start-recent listitem") == Names{"Alpha", "Zulu"});
	choose(app, "#start-location-0-sorting", "date");
	CHECK(texts("#start-location-0 listitem") == Names{"Older", "Beta"});
	choose(app, "#start-template-category", "scoring");
	CHECK(texts("#start-templates listitem") == Names{"Strings"});
	CHECK(selectedRow("#start-templates") == "Strings");
	choose(app, "#start-template-category", "recording"); // the selected template isn't listed: no row is selected
	CHECK(selectedRow("#start-templates").empty());
	choose(app, "#start-template-category", "scoring");
	REQUIRE(app.waitUntil(
		[&app] { return app.call("settings.get", {{"key", "hub.templateCategory"}}).at("value") == "scoring"; }));
	CHECK(app.call("settings.get", {{"key", "hub.sorting"}}).at("value") ==
		Json{{"templates", "date"}, {"recent", "name"}, {utf8(songs), "date"}});
	// The rows act on what they show.
	click(app, "#start-recent listitem[value=0]", 2);
	REQUIRE(app.waitUntil([&app, &dir] { return location(app) == utf8(dir.path() / "Alpha.dawproject"); }));

	// Display File Paths and Template Descriptions shows a template's description under its name; the start screen
	// opens sorted and filtered as the settings say.
	app.call("settings.set", {{"key", "hub.showFilePaths"}, {"value", true}});
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&texts] { return texts("#start-templates listitem") == Names{"Strings Four sections"}; }));
	CHECK(test::selectedOption(app, "#start-templates-sorting") == "Date Modified");
	CHECK(test::selectedOption(app, "#start-template-category") == "Scoring");
	CHECK(test::selectedOption(app, "#start-recent-sorting") == "Name");
	CHECK_THAT(texts("#start-recent listitem").at(0), ContainsSubstring("Alpha.dawproject"));
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("the start screen's audio settings choose the audio driver, and the Control Panel button follows its driver",
	"[ui]")
{
	std::vector<std::unique_ptr<gnubase::audio::Backend>> backends;
	backends.push_back(std::make_unique<gnubase::audio::DummyBackend>());
	backends.push_back(std::make_unique<TestBackend>());
	test::UiApp app({900, 640}, gnubase::midi::makeBackends(), std::move(backends));
	app.appUi().showProject();
	app.call("settings.reset", {{"key", "audio.backend"}});
	app.call("settings.reset", {{"key", "audio.device"}});
	app.appUi().openStartScreen();

	// The Audio Driver select lists the devices of audio.devices, one option each, with the current device of
	// audio.get selected; the Control Panel button is disabled while its driver has no control panel (reference
	// manual p. 121).
	const Json current = app.call("audio.get").at("device");
	REQUIRE(current.at("backend") == "dummy");
	REQUIRE(current.at("id") == "dummy");
	REQUIRE(current.at("controlPanel") == false);
	const auto optionTexts = [&app]
	{
		std::vector<std::string> found;
		for (const Json& option : test::selectOptions(app, "#hub-audio-driver"))
			found.push_back(option.at("text").get<std::string>());
		return found;
	};
	REQUIRE(app.waitUntil([&optionTexts]
		{ return optionTexts() == std::vector<std::string>{"Dummy device (dummy)", "Test device (test)"}; }));
	CHECK(elements(app, "#hub-audio-driver").at(0).at("attributes").at("value") == "0");
	CHECK(elements(app, "#hub-control-panel").at(0).at("attributes").contains("disabled"));

	// Choosing a device sends audio.setDevice, which opens it, and remembers it as the settings audio.backend and
	// audio.device; the select then shows the device that runs.
	choose(app, "#hub-audio-driver", "1");
	REQUIRE(app.waitUntil(
		[&app]
		{
			return app.call("settings.get", {{"key", "audio.backend"}}).at("value") == "test" &&
				app.call("settings.get", {{"key", "audio.device"}}).at("value") == "test";
		}));
	CHECK(app.call("audio.get").at("device").at("backend") == "test");
	CHECK(app.call("audio.get").at("device").at("id") == "test");
	CHECK(elements(app, "#hub-audio-driver").at(0).at("attributes").at("value") == "1");
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("the start screen's Play Test Signal plays the test signal, which its Output Level meter shows", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const auto checked = [&app]
	{ return elements(app, "#hub-test-signal").at(0).value("attributes", Json::object()).contains("checked"); };
	const auto playing = [&app] { return app.call("audio.get").at("testSignal").at("playing").get<bool>(); };
	const auto levels = [&app]
	{
		std::vector<std::string> found;
		for (const Json& meter : elements(app, "#hub-output-level meter"))
			found.push_back(meter.value("attributes", Json::object()).value("value", std::string()));
		return found;
	};
	const auto openStartScreen = [&app]
	{
		app.appUi().openStartScreen();
		// audio.get answered: the Audio Driver select lists the current device.
		REQUIRE(app.waitUntil([&app] { return !test::selectOptions(app, "#hub-audio-driver").empty(); }));
	};

	// With the default stereo output as the main mix, Play Test Signal switches audio.testSignal on, and the Output
	// Level meter shows the main mix's peaks while it plays (reference manual p. 122).
	openStartScreen();
	CHECK(!disabled(app, "#hub-test-signal"));
	CHECK(!checked());
	click(app, "#hub-test-signal");
	// The button switches itself and the engine before its answer comes, which starts the meter's reading: render
	// until the meter has read it.
	REQUIRE(app.waitUntil([&] { return playing() && checked(); }));
	REQUIRE(app.waitUntil(
		[&]
		{
			app.call("audio.render", {{"frames", 4800}});
			return levels() == std::vector<std::string>{"-20.0", "-20.0"};
		}));
	click(app, "#hub-test-signal");
	REQUIRE(app.waitUntil([&] { return !playing() && !checked(); }));
	CHECK(app.waitUntil([&levels] { return levels() == std::vector<std::string>{"-200", "-200"}; })); // silence

	// Closing the start screen switches it off.
	click(app, "#hub-test-signal");
	REQUIRE(app.waitUntil(playing));
	click(app, "#start-screen button[result=cancel]");
	REQUIRE(app.waitUntil([&] { return !playing(); }));

	// Without a stereo output as the main mix it is disabled.
	const Json surround = app.call("bus.add", {{"direction", "output"}, {"format", "5.1"}}).at("bus").at("id");
	app.call("bus.set", {{"bus", surround}, {"mainMix", true}});
	openStartScreen();
	CHECK(disabled(app, "#hub-test-signal"));
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("the start screen's Play Project Preview plays a project's preview without opening it", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call(
		"audio.setDevice", {{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 30}});
	constexpr size_t previewFrames = size_t{5} * 48000;
	constexpr size_t toneFrames = size_t{3} * 48000;
	const test::TempDir dir;
	test::Audio audio;
	audio.channels = 2;
	audio.sampleRate = 48000;
	audio.samples.assign(toneFrames * 2, 0.5f);
	test::writeWav(dir.path() / "tone.wav", audio);
	const ObjectId media =
		app.call("media.add", {{"path", utf8(dir.path() / "tone.wav")}}).at("media").at("id").get<ObjectId>();
	const ObjectId clip = app.call("clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	const ObjectId track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}})
							   .at("track")
							   .at("id")
							   .get<ObjectId>();
	app.call("audioEvent.add",
		{{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0},
			{"length", static_cast<int64_t>(toneFrames)}});
	app.call("project.createPreview");
	const auto capture = [&app](int channel, size_t start, size_t frames)
	{
		return app.call("audio.capture", {{"channel", channel}, {"start", start}, {"frames", frames}})
			.at("samples")
			.get<std::vector<float>>();
	};
	const std::vector<float> preview = capture(0, 0, previewFrames);
	const fs::path with = dir.path() / "With.dawproject";
	app.call("project.save", {{"path", utf8(with)}});
	// A project without a preview, the newest of the two.
	app.call("project.new");
	app.call("track.add", {{"type", "audio"}});
	const fs::path without = dir.path() / "Without.dawproject";
	app.call("project.save", {{"path", utf8(without)}});

	const auto rightClick = [&app](const std::string& selector)
	{
		REQUIRE(app.waitUntil([&app, &selector] { return shown(app, selector); }));
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, gnubase::ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return elements(app, "#start-recent listitem").size() == 2; }));
	// Play Project Preview is only available for a project that has one (reference manual p. 122).
	rightClick("#start-recent listitem[value=0]");
	CHECK(disabled(app, "#play-preview"));
	click(app, "#start-screen");
	rightClick("#start-recent listitem[value=1]");
	CHECK(!disabled(app, "#play-preview"));

	// It plays without opening the project, and the start screen stays open.
	click(app, "#play-preview");
	REQUIRE(app.waitUntil([&app] { return app.call("project.preview").at("playing").get<bool>(); }));
	CHECK(shown(app, "#start-screen"));
	CHECK(app.call("project.revision").at("modified").get<bool>() == false); // Without stays as it is
	app.call("audio.render", {{"frames", previewFrames}});
	CHECK(capture(0, previewFrames, previewFrames) == preview);
	REQUIRE(app.waitUntil([&app] { return !app.call("project.preview").at("playing").get<bool>(); }));

	// Closing the start screen stops the preview it plays.
	rightClick("#start-recent listitem[value=1]");
	click(app, "#play-preview");
	REQUIRE(app.waitUntil([&app] { return app.call("project.preview").at("playing").get<bool>(); }));
	click(app, "#start-screen button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !app.call("project.preview").at("playing").get<bool>(); }));
}

TEST_CASE("the Project menu's Project Preview items create, start, remove and toggle the setting", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call(
		"audio.setDevice", {{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 30}});
	const test::TempDir dir;
	test::Audio audio;
	audio.channels = 2;
	audio.sampleRate = 48000;
	audio.samples.assign(size_t{3} * 48000 * 2, 0.5f);
	test::writeWav(dir.path() / "tone.wav", audio);
	const ObjectId media =
		app.call("media.add", {{"path", utf8(dir.path() / "tone.wav")}}).at("media").at("id").get<ObjectId>();
	const ObjectId clip = app.call("clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	const ObjectId track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}})
							   .at("track")
							   .at("id")
							   .get<ObjectId>();
	app.call("audioEvent.add",
		{{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0},
			{"length", static_cast<int64_t>(3 * 48000)}});

	const auto open = [&app]
	{
		app.ui().click(std::nullopt, {"#menu-bar button[menu=project-menu]", 0, std::nullopt},
			gnubase::ui::MouseButton::Left, 1, {});
		app.ui().move(std::nullopt, {"#project-preview-submenu", 0, std::nullopt});
		app.shell().step(std::chrono::milliseconds(0));
	};
	const auto close = [&app]
	{
		app.ui().key(std::nullopt, "Escape");
		app.shell().step(std::chrono::milliseconds(0));
	};
	const std::string create = "menuitem[command='project.preview.create']";
	const std::string remove = "menuitem[command='project.preview.remove']";
	const std::string toggle = "menuitem[command='project.preview.createWhenClosing']";
	const auto checked = [&app](const std::string& selector)
	{
		const Json found = elements(app, selector);
		REQUIRE(found.size() == 1);
		return found[0].value("attributes", Json::object()).contains("checked");
	};

	CHECK(app.call("settings.get", {{"key", "project.createPreviewWhenClosing"}}).at("value") == false);
	open();
	CHECK(!disabled(app, create));
	CHECK(disabled(app, remove)); // there is no preview yet
	CHECK(!disabled(app, "menuitem[command='project.preview.setStart']"));
	CHECK(!checked(toggle));
	close();

	// Set Preview Start to Cursor starts the preview at the project cursor.
	app.call("transport.locate", {{"position", 48000}});
	open();
	click(app, "menuitem[command='project.preview.setStart']");
	REQUIRE(app.waitUntil([&app] { return app.call("project.preview").at("start") == 48000; }));

	// Create makes a preview, which Remove takes away again.
	open();
	click(app, create);
	REQUIRE(app.waitUntil([&app] { return app.call("project.preview").at("available").get<bool>(); }));
	open();
	CHECK(!disabled(app, remove));
	click(app, remove);
	REQUIRE(app.waitUntil([&app] { return !app.call("project.preview").at("available").get<bool>(); }));

	// Create when Closing Projects is a user setting. Create stays enabled while it is on.
	open();
	click(app, toggle);
	REQUIRE(app.waitUntil([&app]
		{ return app.call("settings.get", {{"key", "project.createPreviewWhenClosing"}}).at("value").get<bool>(); }));
	open();
	CHECK(checked(toggle));
	CHECK(!disabled(app, create));
	close();
	open();
	click(app, toggle);
	REQUIRE(app.waitUntil([&app]
		{ return !app.call("settings.get", {{"key", "project.createPreviewWhenClosing"}}).at("value").get<bool>(); }));
	open();
	CHECK(!disabled(app, create));
	CHECK(!checked(toggle));
	close();

	// Through external hardware it is made in real time: its progress shows, with Cancel. Nothing drives the device
	// here.
	app.call("externalEffect.add", {{"name", "Tank"}});
	const Json channel = app.call("project.get").at("channels").at(0).at("id");
	app.call("plugin.insert", {{"channel", channel}, {"plugin", "external:Tank"}});
	open();
	click(app, create);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#render-progress-dialog"); }));
	click(app, "#render-progress-dialog button[result=cancel]");
	REQUIRE(app.waitUntil(
		[&app]
		{
			const Json jobs = app.call("job.list").at("jobs");
			return !jobs.empty() && jobs.back().at("kind") == "project.createPreview" &&
				jobs.back().at("state") == "cancelled";
		}));
	CHECK(app.waitUntil([&app] { return !shown(app, "#render-progress-dialog"); }));
	CHECK(app.call("project.preview").at("available") == false);
}

TEST_CASE(
	"Play Test Signal clicked while the start screen's audio.get is out still stops as the start screen closes", "[ui]")
{
	test::CommandHolds holds; // declared before the app: its engine's command thread waits in hold()
	test::UiApp app({900, 640});
	const test::ReleaseHolds releaseHolds{holds};
	app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", CommandInfo{}.parameters, Json::object(), false},
		[&holds](CommandContext&) { return holds.hold(); });
	Client holder(app.engine(), "holder");
	app.appUi().showProject();
	gnubase::ui::EngineBinding& binding = app.appUi().binding();

	// The engine answers the start screen's audio.get, from before the click, and then holds: the click's
	// audio.testSignal waits behind the hold while the UI hands audio.get's answer on, and the start screen closes
	// before the click's answer comes. Its audio.get goes out as audio.devices' answer comes, and the holds let each
	// through on its own.
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	app.appUi().openStartScreen();
	holder.send("test.hold"); // after audio.devices
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	REQUIRE(app.waitUntil([&binding] { return binding.waiting("audio.devices") == 0; })); // audio.get went out
	holder.send("test.hold");                                                             // after audio.get
	holds.release(2);
	REQUIRE(holds.waitEntered(3));
	CHECK(test::selectOptions(app, "#hub-audio-driver").empty()); // audio.get's answer isn't handed on yet
	click(app, "#hub-test-signal");
	REQUIRE(app.waitUntil([&app] { return !test::selectOptions(app, "#hub-audio-driver").empty(); }));
	CHECK(elements(app, "#hub-test-signal").at(0).value("attributes", Json::object()).contains("checked"));
	click(app, "#start-screen button[result=cancel]");
	holds.release(3);
	REQUIRE(app.waitUntil([&binding] { return binding.waiting("audio.testSignal") == 0; }));
	CHECK(!app.call("audio.get").at("testSignal").at("playing").get<bool>());
}

namespace
{
	// The device ports of the main mix, as audio.ports gives them.
	Json mainMixPorts(test::UiApp& app)
	{
		const Json ports = app.call("audio.ports");
		for (const Json& bus : ports.at("busses"))
			if (bus.at("bus") == ports.at("mainMix"))
				return bus.at("ports");
		return nullptr;
	}

	// Opens the start screen and waits until its Select Stereo Output lists the device's output pairs.
	void openWithStereoOutputs(test::UiApp& app, size_t pairs)
	{
		app.appUi().openStartScreen();
		REQUIRE(
			app.waitUntil([&app, pairs] { return test::selectOptions(app, "#hub-stereo-output").size() == pairs; }));
	}

	std::string stereoOutput(test::UiApp& app)
	{
		return elements(app, "#hub-stereo-output").at(0).at("attributes").value("value", std::string());
	}

	bool modified(test::UiApp& app)
	{
		return app.call("project.revision").at("modified").get<bool>();
	}
}

TEST_CASE("the start screen's Select Stereo Output sets the main mix's ports, of the project or for new ones", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("audio.setDevice", {{"outputChannels", 4}});
	const Json front = Json::array({"Output 1", "Output 2"});
	const Json back = Json::array({"Output 3", "Output 4"});

	// The device's outputs as stereo pairs, with the main mix's selected (reference manual pp. 121-122).
	openWithStereoOutputs(app, 2);
	std::vector<std::string> texts;
	for (const Json& option : test::selectOptions(app, "#hub-stereo-output"))
		texts.push_back(option.at("text").get<std::string>());
	CHECK(texts == std::vector<std::string>{"Output 1 - Output 2", "Output 3 - Output 4"});
	CHECK(stereoOutput(app) == "0");
	CHECK(!disabled(app, "#hub-stereo-output"));

	// Without a project open, as when GNUbase starts, it sets the output that new empty projects take: the project
	// that stands for none gets it without an undo step, so that creating one doesn't ask to save it (p. 120).
	choose(app, "#hub-stereo-output", "1");
	REQUIRE(app.waitUntil([&] { return mainMixPorts(app) == back && !modified(app) && stereoOutput(app) == "1"; }));
	app.call("project.new");
	CHECK(mainMixPorts(app) == back);
	click(app, "#start-screen button[result=cancel]");

	// With a project open, here the one project.new made, it changes that project's main mix, as one undo step.
	openWithStereoOutputs(app, 2);
	CHECK(stereoOutput(app) == "1");
	choose(app, "#hub-stereo-output", "0");
	REQUIRE(app.waitUntil([&] { return mainMixPorts(app) == front && stereoOutput(app) == "0"; }));
	CHECK(modified(app));
	app.call("history.undo");
	CHECK(mainMixPorts(app) == back);
	click(app, "#start-screen button[result=cancel]");

	// Like Play Test Signal, it is disabled without a stereo output as the main mix, which is on no pair: an empty
	// option stands for it.
	const Json surround = app.call("bus.add", {{"direction", "output"}, {"format", "5.1"}}).at("bus").at("id");
	app.call("bus.set", {{"bus", surround}, {"mainMix", true}});
	openWithStereoOutputs(app, 3);
	CHECK(stereoOutput(app).empty());
	CHECK(disabled(app, "#hub-stereo-output"));
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("the start screen's Select Stereo Output skips hidden ports and shows the ports' Show As names", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("audio.setDevice", {{"outputChannels", 6}});
	app.call("audio.setPort", {{"input", false}, {"name", "Output 1"}, {"showAs", "Main L"}});
	app.call("audio.setPort", {{"input", false}, {"name", "Output 4"}, {"visible", false}});

	// The pair with the hidden port isn't offered, so the options' values count the listed pairs only.
	openWithStereoOutputs(app, 2);
	std::vector<std::string> texts;
	for (const Json& option : test::selectOptions(app, "#hub-stereo-output"))
		texts.push_back(option.at("text").get<std::string>());
	CHECK(texts == std::vector<std::string>{"Main L - Output 2", "Output 5 - Output 6"});
	CHECK(stereoOutput(app) == "0");
	choose(app, "#hub-stereo-output", "1");
	const Json last = Json::array({"Output 5", "Output 6"});
	REQUIRE(app.waitUntil([&] { return mainMixPorts(app) == last && stereoOutput(app) == "1"; }));
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("the start screen's Select Stereo Output changes the Default output preset that new projects take", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("audio.setDevice", {{"outputChannels", 4}});
	// A Default output preset is what new empty projects take, rather than the last used busses (p. 120).
	app.call("bus.savePreset", {{"direction", "output"}, {"name", "Default"}});

	openWithStereoOutputs(app, 2);
	choose(app, "#hub-stereo-output", "1");
	const Json back = Json::array({"Output 3", "Output 4"});
	REQUIRE(app.waitUntil([&] { return mainMixPorts(app) == back && !modified(app) && stereoOutput(app) == "1"; }));
	const Json presets = app.call("settings.get", {{"key", "audio.busPresets"}}).at("value");
	CHECK(presets.at("output").at("Default").at(0).at("ports") == back);
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("the start screen's Audio Driver select doesn't choose a device when the current one isn't listed", "[ui]")
{
	std::vector<std::unique_ptr<gnubase::audio::Backend>> backends;
	backends.push_back(std::make_unique<gnubase::audio::DummyBackend>());
	backends.push_back(std::make_unique<TestBackend>());
	test::UiApp app({900, 640}, gnubase::midi::makeBackends(), std::move(backends));
	app.appUi().showProject();

	// A device that can't be opened, without a fallback: no device is open, so the current device of audio.get is
	// null and isn't among the select's options.
	const Result failed = Client(app.engine()).call("audio.setDevice", {{"backend", "test"}, {"device", "gone"}});
	REQUIRE(!failed.ok());
	CHECK(app.call("audio.get").at("device").is_null());
	const Json backendBefore = app.call("settings.get", {{"key", "audio.backend"}}).at("value");
	const Json deviceBefore = app.call("settings.get", {{"key", "audio.device"}}).at("value");
	const auto setDeviceCalls = [&app]
	{
		size_t count = 0;
		const Json log = app.call("engine.commandLog");
		const Json& commands = log.at("commands");
		for (const Json& entry : commands)
			if (entry.at("command") == "audio.setDevice")
				++count;
		return count;
	};
	const size_t before = setDeviceCalls();

	// The select gets an empty option for the unlisted current device, selected, so that the drop-down doesn't
	// pick the first device on its own; no audio.setDevice goes out.
	app.appUi().openStartScreen();
	const auto value = [&app]
	{ return elements(app, "#hub-audio-driver").at(0).at("attributes").value("value", std::string("unset")); };
	const auto options = [&app] { return test::selectOptions(app, "#hub-audio-driver").size(); };
	REQUIRE(app.waitUntil([&] { return options() == 3 && value().empty(); }));
	for (int i = 0; i < 5; ++i) // let the drop-down update, which picks the first option when none is selected
		app.shell().step(std::chrono::milliseconds(0));
	CHECK(value().empty());
	CHECK(setDeviceCalls() == before);
	CHECK(app.call("settings.get", {{"key", "audio.backend"}}).at("value") == backendBefore);
	CHECK(app.call("settings.get", {{"key", "audio.device"}}).at("value") == deviceBefore);
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("the start screen's user location lists act on the row of the list that was selected", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path first = dir.path() / "First";
	const fs::path second = dir.path() / "Second";
	for (const fs::path& folder : {first, second})
		fs::create_directories(folder);
	app.call("track.add", {{"type", "audio"}});
	app.call("project.save", {{"path", utf8(first / "One.dawproject")}});
	app.call("project.new");
	app.call("track.add", {{"type", "audio"}});
	app.call("project.save", {{"path", utf8(second / "Two.dawproject")}});
	app.call("project.new");
	app.call("settings.set", {{"key", "hub.userLocations"}, {"value", Json::array({utf8(first), utf8(second)})}});
	const auto texts = [&app](const std::string& selector)
	{
		std::vector<std::string> found;
		for (const Json& element : elements(app, selector))
			found.push_back(element.at("text").get<std::string>());
		return found;
	};
	const auto rightClick = [&app](const std::string& selector)
	{
		REQUIRE(app.waitUntil([&app, &selector] { return shown(app, selector); }));
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, gnubase::ui::MouseButton::Right, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};

	// A row selected in one location list leaves the other without one, so a double click on a row of the second
	// opens the second's project, not the first's.
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil(
		[&texts]
		{
			return texts("#start-location-0 listitem") == std::vector<std::string>{"One"} &&
				texts("#start-location-1 listitem") == std::vector<std::string>{"Two"};
		}));
	click(app, "#start-location-0 listitem");
	click(app, "#start-location-1 listitem", 2); // double click
	REQUIRE(app.waitUntil([&app, &second] { return location(app) == utf8(fs::absolute(second / "Two.dawproject")); }));
	CHECK(!shown(app, "#start-screen"));

	// The same for the menu: a right click on a row of the second list and Rename... renames the second's project.
	app.call("project.new");
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&texts] { return texts("#start-location-1 listitem") == std::vector<std::string>{"Two"}; }));
	click(app, "#start-location-0 listitem");
	rightClick("#start-location-1 listitem");
	click(app, "#rename-location");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#template-name"); }));
	app.ui().text(std::nullopt, "Renamed");
	click(app, "#save-template-dialog button.primary");
	REQUIRE(
		app.waitUntil([&texts] { return texts("#start-location-1 listitem") == std::vector<std::string>{"Renamed"}; }));
	CHECK(fs::is_regular_file(second / "Renamed.dawproject"));
	CHECK(!fs::exists(second / "Two.dawproject"));
	CHECK(fs::is_regular_file(first / "One.dawproject")); // the first list's project is untouched
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("a location in hub.projectsPageOrder but not in hub.userLocations gets no list of the Projects page", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path first = dir.path() / "First";
	const fs::path second = dir.path() / "Second";
	for (const fs::path& folder : {first, second})
		fs::create_directories(folder);
	app.call("settings.set", {{"key", "hub.userLocations"}, {"value", Json::array({utf8(first)})}});
	// A path removed from hub.userLocations through MCP or Lua stays in hub.projectsPageOrder.
	app.call("settings.set",
		{{"key", "hub.projectsPageOrder"}, {"value", Json::array({"recent", utf8(first), utf8(second), "templates"})}});
	const auto texts = [&app](const std::string& selector)
	{
		std::vector<std::string> found;
		for (const Json& element : elements(app, selector))
			found.push_back(element.at("text").get<std::string>());
		return found;
	};

	// The start screen gives it no column, and the Hub Settings no row, so that OK doesn't make it a user location
	// again.
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil(
		[&texts, &first]
		{
			return texts("#start-columns .column h2") == std::vector<std::string>{"Recent", utf8(first), "Templates"};
		}));
	click(app, "#hub-settings");
	REQUIRE(app.waitUntil(
		[&texts, &first]
		{
			return texts("#hub-lists listitem") ==
				std::vector<std::string>{"Recent Projects", utf8(first), "Project Templates"};
		}));
	click(app, "#hub-settings-ok");
	REQUIRE(app.waitUntil(
		[&texts, &first]
		{
			return texts("#start-columns .column h2") == std::vector<std::string>{"Recent", utf8(first), "Templates"};
		}));
	CHECK(app.call("settings.get", {{"key", "hub.userLocations"}}).at("value") == Json::array({utf8(first)}));
	click(app, "#start-screen button[result=cancel]");
}

TEST_CASE("quitting while the start screen's menu asks about a template doesn't open the start screen again", "[ui]")
{
	const auto menuItem = GENERATE(table<std::string, std::string>(
		{{"#rename-template", "#save-template-dialog"}, {"#delete-template", "#delete-template-dialog"}}));
	const std::string item = std::get<0>(menuItem);
	const std::string dialog = std::get<1>(menuItem);
	test::UiApp app({900, 640});
	app.appUi().showProject();
	app.call("project.saveTemplate", {{"name", "Band"}});
	app.call("track.add", {{"type", "audio"}});
	app.appUi().openStartScreen();
	REQUIRE(app.waitUntil([&app] { return elements(app, "#start-templates listitem").size() == 1; }));
	app.ui().click(
		std::nullopt, {"#start-templates listitem[value=0]", 0, std::nullopt}, gnubase::ui::MouseButton::Right, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	click(app, item);
	REQUIRE(app.waitUntil([&app, &dialog] { return shown(app, dialog); }));

	// The quit request closes the dialog, and its question comes next instead of the start screen.
	closeLastWindow(app);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	CHECK(elements(app, dialog).empty());
	CHECK(elements(app, "#start-screen").empty());
	CHECK(app.call("project.templates").at("templates").size() == 1);
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return !app.shell().running(); }));
}

TEST_CASE("File > Save as Template and Back up Project", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	app.call("track.add", {{"type", "audio"}});

	fileMenu(app, "file.saveTemplate");
	click(app, "#template-name");
	app.ui().text(std::nullopt, "Drums");
	click(app, "#save-template-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return app.call("project.templates").at("templates").size() == 1; }));
	CHECK(app.call("project.templates").at("templates")[0].at("name") == "Drums");

	const std::string song = utf8(dir.path() / "Song.dawproject");
	app.call("project.save", {{"path", song}});
	test::writeWav(dir.path() / "Mixdown" / "Song.wav", {std::vector<float>(480, 0.25f), 1, 48000});

	// Back up Project asks for the folder, then shows its options: the project file's name, and the project stays.
	fileMenu(app, "file.backup");
	CHECK(answer(app, {dir.path() / "Backup"}).kind == gnubase::ui::FileDialogKind::Folder);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#backup-project-dialog"); }));
	CHECK(elements(app, "#backup-name").at(0).at("attributes").at("value") == "Song");
	CHECK(elements(app, "#backup-keep-active").at(0).at("attributes").contains("checked"));
	for (const char* option :
		{"#backup-minimize", "#backup-offline", "#backup-remove-unused", "#backup-skip-video", "#backup-skip-mixdown"})
		CHECK(!elements(app, option).at(0).at("attributes").contains("checked"));
	click(app, "#backup-project-dialog button.primary");
	REQUIRE(app.waitUntil([&dir] { return fs::exists(dir.path() / "Backup" / "Song.dawproject"); }));
	CHECK(fs::exists(dir.path() / "Backup" / "Mixdown" / "Song.wav"));
	CHECK(location(app) == song);
	// Its progress dialog closes once it's done.
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#backup-progress-dialog"); }));
	CHECK(!shown(app, "#project-error-dialog"));

	// Cancelled, it backs nothing up.
	fileMenu(app, "file.backup");
	answer(app, {dir.path() / "Cancelled"});
	click(app, "#backup-project-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#backup-project-dialog"); }));
	CHECK(!fs::exists(dir.path() / "Cancelled"));

	// Another name, without the Mixdown folder, and the backup goes on as the project.
	fileMenu(app, "file.backup");
	answer(app, {dir.path() / "Final"});
	click(app, "#backup-name");
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "Final Mix");
	click(app, "#backup-keep-active");
	click(app, "#backup-skip-mixdown");
	click(app, "#backup-project-dialog button.primary");
	const std::string renamed = utf8(dir.path() / "Final" / "Final Mix.dawproject");
	REQUIRE(app.waitUntil([&app, &renamed] { return location(app) == renamed; }, std::chrono::seconds(30)));
	CHECK(!fs::exists(dir.path() / "Final" / "Mixdown"));
	CHECK(app.call("project.get").at("name") == "Final Mix");
}

namespace
{
	// The parameters of the last project.backup that ran.
	Json lastBackup(test::UiApp& app)
	{
		Json parameters;
		const Json log = app.call("engine.commandLog");
		for (const Json& entry : log.at("commands"))
			if (entry.at("command") == "project.backup")
				parameters = entry.at("parameters");
		return parameters;
	}

	// Waits until no job runs, and returns the last one.
	Json lastJob(test::UiApp& app)
	{
		Json jobs;
		REQUIRE(app.waitUntil(
			[&app, &jobs]
			{
				jobs = app.call("job.list").at("jobs");
				return std::none_of(
					jobs.begin(), jobs.end(), [](const Json& job) { return job.at("state") == "running"; });
			},
			std::chrono::seconds(60)));
		REQUIRE(!jobs.empty());
		return jobs.back();
	}

	// Whether command ran since the engine started; only commands that aren't queries count.
	bool ran(test::UiApp& app, const std::string& command)
	{
		const Json log = app.call("engine.commandLog").at("commands");
		return std::any_of(
			log.begin(), log.end(), [&command](const Json& entry) { return entry.at("command") == command; });
	}
}

TEST_CASE("Back up Project shows its own backups' progress and outcome, and Cancel stops them", "[ui][slow]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;

	// A project without a file: the name starts as the project's, after which the engine names the backup. Options
	// that have no effect yet can't be chosen; Minimize Audio Files and Remove Unused Files reach the engine.
	app.call("project.set", {{"name", "My Song"}});
	fileMenu(app, "file.backup");
	answer(app, {dir.path() / "Unsaved"});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#backup-project-dialog"); }));
	CHECK(elements(app, "#backup-name").at(0).at("attributes").at("value") == "My Song");
	CHECK(disabled(app, "#backup-offline"));
	CHECK(disabled(app, "#backup-skip-video"));
	CHECK(!disabled(app, "#backup-minimize"));
	click(app, "#backup-minimize");
	click(app, "#backup-remove-unused");
	click(app, "#backup-project-dialog button.primary");
	REQUIRE(app.waitUntil([&dir] { return fs::exists(dir.path() / "Unsaved" / "My Song.dawproject"); }));
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#backup-progress-dialog"); }));
	const Json parameters = lastBackup(app);
	CHECK(parameters.at("minimize") == true);
	CHECK(parameters.at("removeUnused") == true);
	CHECK(!parameters.contains("name"));
	CHECK(!shown(app, "#project-error-dialog"));

	// Done, a backup with files that couldn't be read says which, also two of the same name (#1001).
	for (const fs::path& gone : {dir.path() / "gone.wav", dir.path() / "elsewhere" / "gone.wav"})
		app.call("media.add", {{"path", utf8(gone)}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 48000}});
	fileMenu(app, "file.backup");
	answer(app, {dir.path() / "Missing"});
	click(app, "#backup-project-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK(errorMessage(app) == "The project was backed up without 2 files that couldn't be read: gone.wav, gone.wav.");
	CHECK(!shown(app, "#backup-progress-dialog"));
	closeError(app);
	CHECK(fs::exists(dir.path() / "Missing" / "My Song.dawproject"));

	// A running one shows its progress, and Cancel in there stops it: it leaves nothing behind and says nothing more.
	// It is held at its first progress until job.cancel ran, so that it can't end first (#1015). Had it ended, it would
	// say that it couldn't read gone.wav, rightly: the backup is there.
	const fs::path take = dir.path() / "take.wav";
	test::writeWav(take, {std::vector<float>(size_t{48000} * 10 * 2, 0.25f), 2, 48000}); // 10 s, 4 MB
	app.call("media.add", {{"path", utf8(take)}});
	test::HeldJob held(app.engine(), "project.backup");
	fileMenu(app, "file.backup");
	answer(app, {dir.path() / "Cancelled"});
	click(app, "#backup-project-dialog button.primary");
	REQUIRE(app.waitUntil([&held] { return held.held(); }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&app] { return shown(app, "#backup-progress-dialog"); }));
	CHECK(elements(app, "#backup-progress").size() == 1);
	click(app, "#backup-progress-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return ran(app, "job.cancel"); }));
	CHECK(held.release());
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#backup-progress-dialog"); }));
	const Json cancelled = lastJob(app);
	CHECK(cancelled.at("kind") == "project.backup");
	CHECK(cancelled.at("state") == "cancelled");
	CHECK(!fs::exists(dir.path() / "Cancelled"));
	handleEarlierEvents(app);
	CHECK(!shown(app, "#project-error-dialog"));

	// A backup that another client starts, such as an MCP client or a Lua script, shows nothing here, also when it
	// fails (#944).
	const fs::path notFolder = dir.path() / "file";
	std::ofstream(notFolder) << "not a folder";
	app.call("project.backup", {{"folder", utf8(notFolder / "Backup")}});
	CHECK(lastJob(app).at("state") == "failed");
	handleEarlierEvents(app);
	CHECK(!shown(app, "#project-error-dialog"));
	CHECK(!shown(app, "#backup-progress-dialog"));
}

TEST_CASE(
	"a running backup's progress keeps no other project dialog waiting, and a quit that is cancelled leaves it running",
	"[ui][slow]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	app.call("track.add", {{"type", "audio"}}); // an unsaved change, so that quitting asks
	const fs::path take = dir.path() / "take.wav";
	test::writeWav(take, {std::vector<float>(size_t{48000} * 10 * 2, 0.25f), 2, 48000}); // 10 s, 4 MB
	app.call("media.add", {{"path", utf8(take)}});
	test::HeldJob held(app.engine(), "project.backup");
	fileMenu(app, "file.backup");
	answer(app, {dir.path() / "Backup"});
	click(app, "#backup-project-dialog button.primary");
	REQUIRE(app.waitUntil([&held] { return held.held(); }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&app] { return shown(app, "#backup-progress-dialog"); }));

	// Another project dialog opens while the progress shows, such as another backup's options (#1001).
	app.keys().run("file.backup", Json::object(), app.main(), nullptr);
	answer(app, {dir.path() / "Other"});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#backup-project-dialog"); }));
	click(app, "#backup-project-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#backup-project-dialog"); }));
	CHECK(shown(app, "#backup-progress-dialog"));

	// Quitting asks about the unsaved changes without cancelling the backup first: cancelled, it leaves it running.
	app.keys().run("file.quit", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#discard-changes-dialog"); }));
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#discard-changes-dialog"); }));
	REQUIRE(app.shell().running());
	CHECK(shown(app, "#backup-progress-dialog"));
	CHECK(!ran(app, "job.cancel"));
	CHECK(held.release());
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#backup-progress-dialog"); }));
	CHECK(lastJob(app).at("state") == "done");
	CHECK(!shown(app, "#project-error-dialog"));
}

TEST_CASE("an export that plays a missing file as silence says so", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const Json media =
		app.call("media.add",
			   {{"path", utf8(dir.path() / "gone.wav")}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 48000}})
			.at("media")
			.at("id");
	const Json clip = app.call("clip.add", {{"media", media}}).at("clip").at("id");
	const Json track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id");
	app.call("audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 4800}});
	app.call("mixdown.export", {{"folder", utf8(dir.path())}, {"name", "mix"}, {"start", 0}, {"end", 4800}});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK(errorMessage(app) ==
		"These audio files are missing, so the rendered audio has silence in their place: gone.wav.");
	CHECK(fs::exists(dir.path() / "mix.wav"));
}

TEST_CASE("a backup that couldn't read a folder in the Mixdown folder counts it as a folder", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path project = dir.path() / "Song";
	fs::create_directories(project / "Mixdown" / "Hidden");
	app.call("project.save", {{"path", utf8(project / "Song.dawproject")}});
	const test::Unreadable hidden(project / "Mixdown" / "Hidden");
	if (!hidden.active())
		SKIP("the folder can be listed here anyway, e.g. by root");
	app.call("media.add",
		{{"path", utf8(dir.path() / "gone.wav")}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 48000}});

	fileMenu(app, "file.backup");
	answer(app, {dir.path() / "Backup"});
	click(app, "#backup-project-dialog button.primary");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK(errorMessage(app) ==
		"The project was backed up without 1 file and 1 folder that couldn't be read: gone.wav, Hidden.");
	closeError(app);
}

TEST_CASE("a backup started in another window while one's progress shows shows its own progress there", "[ui][slow]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path take = dir.path() / "take.wav";
	test::writeWav(take, {std::vector<float>(size_t{48000} * 10 * 2, 0.25f), 2, 48000}); // 10 s, 4 MB
	app.call("media.add", {{"path", utf8(take)}});
	// A panel in a window of its own.
	app.appUi().docking().setFloating("history", true);
	const gnubase::ui::Window* floating = app.appUi().docking().windowOf("history");
	REQUIRE(floating != nullptr);
	const gnubase::ui::WindowId panel = floating->id();
	gnubase::ui::Window* window = app.shell().find(panel);
	REQUIRE(window != nullptr);
	// Both backups are held at their first progress until the second one was cancelled, so that the first can't end
	// before and the second still runs then. Only the jobs wait: the commands that the UI sends meanwhile, such as
	// the window layout that docking saves, go on (#1272).
	test::HeldJob held(app.engine(), "project.backup", std::chrono::minutes(1), 2);
	fileMenu(app, "file.backup");
	answer(app, {dir.path() / "First"});
	click(app, "#backup-project-dialog button.primary");
	REQUIRE(app.waitUntil([&held] { return held.job() != 0; }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&app] { return shown(app, "#backup-progress-dialog"); }));

	// File > Back up Project in the panel's own window, while the first backup's progress shows in the main window
	// (#1109).
	const auto shownInPanel = [&app, panel](const std::string& selector)
	{
		const Json found = app.ui().dom(panel, selector, 0).at("elements");
		return found.size() == 1 && found[0].at("visible").get<bool>();
	};
	const auto clickInPanel = [&app, panel, &shownInPanel](const std::string& selector)
	{
		REQUIRE(app.waitUntil([&shownInPanel, &selector] { return shownInPanel(selector); }));
		app.ui().click(panel, {selector, 0, std::nullopt}, gnubase::ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	app.keys().run("file.backup", Json::object(), *window, nullptr);
	answer(app, {dir.path() / "Second"});
	clickInPanel("#backup-project-dialog button.primary");
	REQUIRE(app.waitUntil([&held] { return held.held(); }, std::chrono::seconds(30)));
	// A command that sends an event, as docking's layout saves do, isn't held behind the backups.
	app.call("settings.set", {{"key", "ui.removeTracksWarning"}, {"value", false}});

	// Each window shows its own backup's progress, and the second's Cancel stops only that one.
	REQUIRE(app.waitUntil([&shownInPanel] { return shownInPanel("#backup-progress-dialog"); }));
	CHECK(shown(app, "#backup-progress-dialog"));
	clickInPanel("#backup-progress-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return ran(app, "job.cancel"); }));
	CHECK(!shownInPanel("#backup-progress-dialog"));
	CHECK(shown(app, "#backup-progress-dialog"));
	{
		INFO("a backup's hold lapsed before the second backup was cancelled"); // #1339
		REQUIRE(held.release());
	}
	// The first backup's whole run, as long as lastJob waits on a busy machine.
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#backup-progress-dialog"); }, std::chrono::seconds(60)));
	lastJob(app); // once none runs
	const Json jobs = app.call("job.list").at("jobs");
	std::vector<std::string> states;
	for (const Json& job : jobs)
		if (job.at("kind") == "project.backup")
			states.push_back(job.at("state").get<std::string>());
	CHECK(states == std::vector<std::string>{"done", "cancelled"});
	CHECK(fs::exists(dir.path() / "First" / "Audio" / "take.wav"));
	CHECK(!fs::exists(dir.path() / "Second"));
	handleEarlierEvents(app);
	CHECK(!shown(app, "#project-error-dialog"));
}

TEST_CASE("a backup whose progress's window closes is cancelled, and another one from there reports in the main window",
	"[ui][slow]")
{
	test::UiApp app({1200, 700});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path take = dir.path() / "take.wav";
	test::writeWav(take, {std::vector<float>(size_t{48000} * 10 * 2, 0.25f), 2, 48000}); // 10 s, 4 MB
	app.call("media.add", {{"path", utf8(take)}});
	app.call("media.add",
		{{"path", utf8(dir.path() / "gone.wav")}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 48000}});
	app.appUi().docking().setFloating("history", true);
	const gnubase::ui::Window* floating = app.appUi().docking().windowOf("history");
	REQUIRE(floating != nullptr);
	const gnubase::ui::WindowId panel = floating->id();
	gnubase::ui::Window* window = app.shell().find(panel);
	REQUIRE(window != nullptr);
	const auto shownInPanel = [&app, panel](const std::string& selector)
	{
		const Json found = app.ui().dom(panel, selector, 0).at("elements");
		return found.size() == 1 && found[0].at("visible").get<bool>();
	};
	const auto backUpInPanel = [&app, &shownInPanel, window, panel](const fs::path& folder)
	{
		app.keys().run("file.backup", Json::object(), *window, nullptr);
		answer(app, {folder});
		REQUIRE(app.waitUntil([&shownInPanel] { return shownInPanel("#backup-project-dialog button.primary"); }));
		app.ui().click(
			panel, {"#backup-project-dialog button.primary", 0, std::nullopt}, gnubase::ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};

	// Two backups asked for in the panel's own window: the first shows its progress there, the second runs without
	// (#1109). Both are held at their first progress until the window closed, so that neither can end first.
	test::HeldJob held(app.engine(), "project.backup", std::chrono::minutes(1), 2);
	backUpInPanel(dir.path() / "First");
	REQUIRE(app.waitUntil([&held] { return held.job() != 0; }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&shownInPanel] { return shownInPanel("#backup-progress-dialog"); }));
	backUpInPanel(dir.path() / "Second");
	REQUIRE(app.waitUntil([&held] { return held.held(); }, std::chrono::seconds(30)));

	// Closing that window, which docks the panel back, takes the progress with it: its backup stops, as its Cancel
	// would, rather than run on unseen. The other one runs on and, its window gone, says in the main window that it
	// couldn't read gone.wav (#1206).
	app.shell().requestClose(panel);
	REQUIRE(app.waitUntil([&app, panel] { return app.shell().find(panel) == nullptr; }));
	REQUIRE(app.waitUntil([&app] { return ran(app, "job.cancel"); }));
	CHECK(held.release());
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }, std::chrono::seconds(60)));
	CHECK(errorMessage(app) == "The project was backed up without 1 file that couldn't be read: gone.wav.");
	closeError(app);
	lastJob(app); // once none runs
	const Json jobs = app.call("job.list").at("jobs");
	std::vector<std::string> states;
	for (const Json& job : jobs)
		if (job.at("kind") == "project.backup")
			states.push_back(job.at("state").get<std::string>());
	CHECK(states == std::vector<std::string>{"cancelled", "done"});
	CHECK(!fs::exists(dir.path() / "First"));
	CHECK(fs::exists(dir.path() / "Second" / "Audio" / "take.wav"));
	CHECK(!shown(app, "#backup-progress-dialog"));
}

TEST_CASE(
	"a backup whose window closed before it started shows its refusal or progress in the main window", "[ui][slow]")
{
	test::CommandHolds holds; // declared before the app: its engine's command thread waits in hold()
	test::UiApp app({1200, 700});
	const test::ReleaseHolds releaseHolds{holds};
	app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", CommandInfo{}.parameters, Json::object(), false},
		[&holds](CommandContext&) { return holds.hold(); });
	Client holder(app.engine(), "holder");
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path take = dir.path() / "take.wav";
	test::writeWav(take, {std::vector<float>(size_t{48000} * 10 * 2, 0.25f), 2, 48000}); // 10 s, 4 MB
	app.call("media.add", {{"path", utf8(take)}});
	const fs::path notFolder = dir.path() / "file";
	std::ofstream(notFolder) << "not a folder";
	gnubase::ui::EngineBinding& binding = app.appUi().binding();

	// Back up Project in a panel's own window, whose OK the engine answers only once the window closed: the n-th
	// hold keeps project.backup waiting.
	size_t asked = 0;
	const auto backUpInClosingPanel = [&](const fs::path& folder)
	{
		gnubase::ui::Window& window = panelWindow(app);
		const gnubase::ui::WindowId panel = window.id();
		app.keys().run("file.backup", Json::object(), window, nullptr);
		answer(app, {folder});
		REQUIRE(app.waitUntil(
			[&app, panel]
			{
				const Json found = app.ui().dom(panel, "#backup-project-dialog button.primary", 0).at("elements");
				return found.size() == 1 && found[0].at("visible").get<bool>();
			}));
		holder.send("test.hold");
		REQUIRE(holds.waitEntered(++asked));
		app.ui().click(
			panel, {"#backup-project-dialog button.primary", 0, std::nullopt}, gnubase::ui::MouseButton::Left, 1, {});
		REQUIRE(app.waitUntil([&binding] { return binding.waiting("project.backup") != 0; }));
		app.shell().requestClose(panel);
		REQUIRE(app.waitUntil([&app, panel] { return app.shell().find(panel) == nullptr; }));
		holds.release(asked);
	};

	// Refused, it says why in the main window.
	backUpInClosingPanel(notFolder);
	REQUIRE(app.waitUntil([&app] { return shown(app, "#project-error-dialog"); }));
	CHECK_THAT(errorMessage(app), ContainsSubstring("is a file"));
	closeError(app);

	// Started, it shows its progress in the main window, whose Cancel stops it, rather than run unseen (#1372). The
	// job is held at its first progress until then, so that it can't end first.
	test::HeldJob held(app.engine(), "project.backup");
	backUpInClosingPanel(dir.path() / "Backup");
	REQUIRE(app.waitUntil([&held] { return held.held(); }, std::chrono::seconds(30)));
	REQUIRE(app.waitUntil([&app] { return shown(app, "#backup-progress-dialog"); }));
	click(app, "#backup-progress-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return ran(app, "job.cancel"); }));
	CHECK(held.release());
	CHECK(lastJob(app).at("state") == "cancelled");
	CHECK(!fs::exists(dir.path() / "Backup"));
	CHECK(!shown(app, "#backup-progress-dialog"));
	handleEarlierEvents(app);
	CHECK(!shown(app, "#project-error-dialog"));
}

namespace
{
	// Puts a record-enabled stereo audio track into the project, on the main input bus, which doesn't monitor.
	ObjectId addRecordTrack(Client& client)
	{
		run(client, "settings.set", {{"key", "audio.autoMonitoring"}, {"value", "manual"}});
		const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}});
		run(client, "channel.set", {{"channel", added.at("channel").at("id")}, {"recordEnable", true}});
		return added.at("track").at("id").get<ObjectId>();
	}

	// Records a short take on the record-enabled tracks and waits until it is in the project.
	void recordTake(Client& client)
	{
		run(client, "transport.record");
		run(client, "audio.render", {{"frames", 4800}});
		run(client, "transport.stop");
		run(client, "audio.render", {{"frames", 640}}); // the input still on its way
		REQUIRE(waitForEvent(client, "recording.added"));
	}

	std::vector<std::string> newFiles(Client& client)
	{
		return run(client, "project.newFiles").at("files").get<std::vector<std::string>>();
	}

	// A silent stereo WAV file of 4800 frames, written by the test, as a file of the user's: not by GNUbase.
	fs::path writeSilence(const fs::path& file, int sampleRate = 48000)
	{
		test::Audio audio;
		audio.channels = 2;
		audio.sampleRate = sampleRate;
		audio.samples.assign(size_t{4800} * 2, 0.0f);
		fs::create_directories(file.parent_path());
		test::writeWav(file, audio);
		return file;
	}
}

TEST_CASE("project.newFiles lists the audio files recorded or created since the last save, which revert deletes only "
		  "when asked to",
	"[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 10}});
	const fs::path folder = dir.path() / "Song";
	const fs::path file = folder / "Song.dawproject";
	CHECK(newFiles(client).empty()); // no file yet

	// What the saved version uses is not new: a take recorded before the save. Nor is a file that was in the media
	// folder at the save, which GNUbase didn't write, and comes into the project only afterwards.
	const fs::path old = writeSilence(folder / "Audio" / "old.wav");
	run(client, "project.save", {{"path", utf8(file)}});
	const ObjectId track = addRecordTrack(client);
	recordTake(client);
	const std::vector<std::string> first = newFiles(client);
	REQUIRE(first.size() == 1);
	run(client, "project.save");
	CHECK(newFiles(client).empty());
	run(client, "media.add", {{"path", utf8(old)}});
	CHECK(newFiles(client).empty());

	// Recording and rendering after the save are new, also a take that was undone. A file that the project doesn't
	// use is not, whoever put it there.
	recordTake(client);
	const Json job = run(client, "track.renderInPlace", {{"tracks", {track}}, {"tail", 0}}).at("job");
	REQUIRE(test::waitForJob(client, job.at("id").get<uint64_t>()).at("state") == "done");
	run(client, "history.undo"); // the render, which redo brings back
	writeSilence(folder / "Audio" / "stray.wav");
	const std::vector<std::string> created = newFiles(client);
	REQUIRE(created.size() == 2);
	CHECK(std::find(created.begin(), created.end(), first.front()) == created.end());

	// A template refers to the files where they are, which stay with it: the take, not the render that was undone.
	run(client, "project.saveTemplate", {{"name", "Takes"}});
	CHECK(newFiles(client).size() == 1);
	run(client, "project.deleteTemplate", {{"name", "Takes"}});

	// Keep, the default, leaves them.
	recordTake(client);
	const std::vector<std::string> kept = newFiles(client);
	REQUIRE(kept.size() == 2); // also the undone render, which left the history with this recording
	const Json keep = run(client, "project.revert");
	CHECK(keep.at("deleted").empty());
	for (const std::string& path : kept)
		CHECK(fs::exists(fs::u8path(path)));
	CHECK(newFiles(client).empty()); // the reverted project doesn't use them

	// Delete removes the new ones, and only those.
	addRecordTrack(client);
	recordTake(client);
	const std::vector<std::string> gone = newFiles(client);
	REQUIRE(!gone.empty());
	const Json removed = run(client, "project.revert", {{"deleteNewFiles", true}});
	CHECK(removed.at("deleted").get<std::vector<std::string>>() == gone);
	CHECK(removed.at("failed").empty());
	for (const std::string& path : gone)
		CHECK(!fs::exists(fs::u8path(path)));
	CHECK(fs::exists(fs::u8path(first.front())));
	CHECK(fs::exists(fs::u8path(kept.front())));
	CHECK(fs::exists(old));
	CHECK(fs::exists(folder / "Audio" / "stray.wav"));
	CHECK(!modified(client));
}

TEST_CASE("a take that an exported track archive refers to is no new file, which closing deletes", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 10}});
	const fs::path file = dir.path() / "Song" / "Song.dawproject";
	fs::create_directories(file.parent_path());
	run(client, "project.save", {{"path", utf8(file)}});
	const ObjectId exported = addRecordTrack(client);
	recordTake(client);
	const std::vector<std::string> first = newFiles(client);
	REQUIRE(first.size() == 1);
	const Json exportedChannel = run(client, "project.get").at("channels").at(0).at("id");
	run(client, "channel.set", {{"channel", exportedChannel}, {"recordEnable", false}});
	addRecordTrack(client);
	recordTake(client);
	const std::vector<std::string> both = newFiles(client);
	REQUIRE(both.size() == 2);

	// An archive with the media in it needs no file of the project's.
	const fs::path archive = dir.path() / "Track.dawproject";
	run(client, "track.export", {{"tracks", {exported}}, {"path", utf8(archive)}});
	CHECK(newFiles(client) == both);

	// One that refers to the take keeps it, and not the other track's.
	run(client, "track.export", {{"tracks", {exported}}, {"path", utf8(archive)}, {"copyMedia", false}});
	const std::vector<std::string> other = newFiles(client);
	REQUIRE(other.size() == 1);
	CHECK(other.front() != first.front());

	const char* const command = GENERATE("project.close", "project.revert");
	CAPTURE(command);
	const Json removed = run(client, command, {{"deleteNewFiles", true}});
	CHECK(removed.at("deleted").get<std::vector<std::string>>() == other);
	CHECK(!fs::exists(fs::u8path(other.front())));
	CHECK(fs::exists(fs::u8path(first.front())));
	run(client, "track.import", {{"path", utf8(archive)}});
	CHECK(run(client, "project.get").at("media").at(0).at("path") == first.front());
}

TEST_CASE("a take that an exchange file or a flattened new project refers to where it is stays with it (#3318)",
	"[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 10}});
	const fs::path file = dir.path() / "Song" / "Song.dawproject";
	fs::create_directories(file.parent_path());
	run(client, "project.save", {{"path", utf8(file)}});
	addRecordTrack(client);
	recordTake(client);
	const std::vector<std::string> take = newFiles(client);
	REQUIRE(take.size() == 1);
	// The arranger chain that flattens to a new project spans the take.
	run(client, "track.add", {{"type", "arranger"}, {"timeBase", "linear"}});
	const Json step = run(client, "arranger.add", {{"position", 0}, {"end", 4800}}).at("event");
	run(client, "arranger.setChain", {{"steps", {{{"event", step.at("id")}}}}});
	const fs::path flattened = dir.path() / "flattened";
	const fs::path exported = dir.path() / "Mix.exchange";

	const char* const kind = GENERATE("omf", "aaf", "flatten");
	CAPTURE(kind);
	// Writes the export that has the media in it (embed true) or refers to them where they are, and returns the file
	// the export made.
	const auto write = [&](bool embed) -> std::string
	{
		if (std::string(kind) == "flatten")
		{
			const Json result = run(client, "arranger.flatten",
				{{"destination", "newProject"}, {"folder", utf8(flattened)}, {"embedMedia", embed}});
			return result.at("projects").at(0).at("file").get<std::string>();
		}
		run(client, std::string(kind) + "File.export", {{"file", utf8(exported)}, {"embedMedia", embed}});
		return utf8(exported);
	};

	// An export that has the media in it changes nothing: the take stays a new file, which closing deletes.
	write(true);
	CHECK(newFiles(client) == take);
	// One that refers to the take where it is keeps it, and closing the project without saving doesn't delete it.
	const std::string refers = write(false);
	CHECK(newFiles(client).empty());
	const Json removed = run(client, "project.close", {{"deleteNewFiles", true}});
	CHECK(removed.at("deleted").empty());
	REQUIRE(fs::exists(fs::u8path(take.front())));

	// What was written still finds the take.
	Engine reader(gnubase::audio::makeBackends(), dir.path() / "reader");
	Client reading(reader);
	if (std::string(kind) == "flatten")
		run(reading, "project.load", {{"path", refers}});
	else
		run(reading, std::string(kind) + "File.import", {{"file", refers}});
	CHECK(fs::equivalent(fs::u8path(run(reading, "project.get").at("media").at(0).at("path").get<std::string>()),
		fs::u8path(take.front())));
}

TEST_CASE("project.newFiles lists takes that were undone and dropped from the history, and a take that was recording "
		  "during the save",
	"[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 10}});
	const fs::path file = dir.path() / "Song" / "Song.dawproject";
	fs::create_directories(file.parent_path());
	run(client, "project.save", {{"path", utf8(file)}});
	addRecordTrack(client);

	// Recording after the undo drops the undone step, and the first take with it.
	recordTake(client);
	const std::vector<std::string> first = newFiles(client);
	REQUIRE(first.size() == 1);
	run(client, "history.undo");
	recordTake(client);
	const std::vector<std::string> both = newFiles(client);
	CHECK(both.size() == 2);
	CHECK(std::find(both.begin(), both.end(), first.front()) != both.end());

	// The file of a take that is recording is there at the save, but the take comes into the project after it.
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 4800}});
	run(client, "project.save");
	CHECK(newFiles(client).empty());
	run(client, "audio.render", {{"frames", 4800}});
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});
	REQUIRE(waitForEvent(client, "recording.added"));
	const std::vector<std::string> across = newFiles(client);
	REQUIRE(across.size() == 1);
	const Json removed = run(client, "project.revert", {{"deleteNewFiles", true}});
	CHECK(removed.at("deleted").get<std::vector<std::string>>() == across);
	CHECK(!fs::exists(fs::u8path(across.front())));
	for (const std::string& path : both)
		CHECK(fs::exists(fs::u8path(path)));
}

TEST_CASE("a file imported from where it is is no new file, also in the project's media folder", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const fs::path folder = dir.path() / "Song";
	const fs::path file = folder / "Song.dawproject";
	fs::create_directories(folder);
	run(client, "project.save", {{"path", utf8(file)}});

	// GNUbase writes a mixdown into the media folder, and the project is saved after it.
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 10}});
	const Json mix = run(
		client, "mixdown.export", {{"folder", utf8(folder / "Audio")}, {"name", "mix"}, {"start", 0}, {"end", 4800}})
						 .at("job");
	const Json mixed = test::waitForJob(client, mix.at("id").get<uint64_t>());
	REQUIRE(mixed.at("state") == "done");
	const std::string exported = mixed.at("result").at("files").at(0).at("path").get<std::string>();
	run(client, "project.save");

	// The user puts originals into the media folder after the save and imports them, which uses them where they are,
	// as the export from before the save is.
	const fs::path added = writeSilence(folder / "Audio" / "added.wav");
	const fs::path imported = writeSilence(folder / "Audio" / "imported.wav");
	run(client, "media.add", {{"path", utf8(added)}});
	const Json job = run(client, "audioFile.import", {{"files", {utf8(imported), exported}}, {"copy", true}}).at("job");
	const Json done = test::waitForJob(client, job.at("id").get<uint64_t>());
	REQUIRE(done.at("state") == "done");
	CHECK(done.at("result").at("job").is_null()); // nothing to copy: it is in the project folder
	CHECK(run(client, "project.get").at("media").size() == 3);

	CHECK(newFiles(client).empty());
	const Json removed = run(client, "project.revert", {{"deleteNewFiles", true}});
	CHECK(removed.at("deleted").empty());
	CHECK(fs::exists(added));
	CHECK(fs::exists(imported));
	CHECK(fs::exists(fs::u8path(exported)));
}

TEST_CASE("an export from before the save that media.locate finds for a missing file is no new file", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 10}});
	const fs::path folder = dir.path() / "Song";
	const fs::path file = folder / "Song.dawproject";
	fs::create_directories(folder);
	const fs::path elsewhere = writeSilence(dir.path() / "elsewhere" / "mix.wav");
	run(client, "media.add", {{"path", utf8(elsewhere)}});
	run(client, "project.save", {{"path", utf8(file)}});
	const Json mix = run(
		client, "mixdown.export", {{"folder", utf8(folder / "Audio")}, {"name", "mix"}, {"start", 0}, {"end", 4800}})
						 .at("job");
	REQUIRE(test::waitForJob(client, mix.at("id").get<uint64_t>()).at("state") == "done");
	run(client, "project.save");

	fs::remove(elsewhere);
	const Json locate = run(client, "media.locate", {{"folder", utf8(folder)}}).at("job");
	const Json located = test::waitForJob(client, locate.at("id").get<uint64_t>());
	REQUIRE(located.at("state") == "done");
	CHECK(located.at("result").at("relinked").size() == 1);
	CHECK(newFiles(client).empty());
}

TEST_CASE("freeze files and the copies that imports and conversions make are new files, and project.revert deletes "
		  "those of them that the client names",
	"[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 10}});
	const fs::path folder = dir.path() / "Song";
	const fs::path file = folder / "Song.dawproject";
	fs::create_directories(folder);
	run(client, "project.save", {{"path", utf8(file)}});
	const fs::path copied = writeSilence(dir.path() / "copied.wav");
	const fs::path converted = writeSilence(dir.path() / "converted.wav", 44100);

	const auto finished = [&client](const Json& job)
	{
		Json done = test::waitForJob(client, job.at("id").get<uint64_t>());
		REQUIRE(done.at("state") == "done");
		return done.at("result");
	};
	const Json import =
		finished(run(client, "audioFile.import", {{"files", {utf8(copied)}}, {"copy", true}}).at("job"));
	finished(import.at("job")); // the copy
	finished(run(client, "audioFile.import", {{"files", {utf8(converted)}}, {"convert", true}}).at("job"));
	finished(run(client, "track.freeze", {{"tracks", {import.at("tracks").at(0)}}, {"tail", 0}}).at("job"));

	// The copy, the converted file and the freeze file, not the originals.
	const std::vector<std::string> created = newFiles(client);
	REQUIRE(created.size() == 3);
	std::vector<fs::path> folders(created.size());
	std::transform(created.begin(), created.end(), folders.begin(),
		[](const std::string& path) { return fs::u8path(path).parent_path().filename(); });
	CHECK(std::count(folders.begin(), folders.end(), "Audio") == 2);
	CHECK(std::count(folders.begin(), folders.end(), "Freeze") == 1);

	// With files, only those are deleted, and only if they are new. The list is sorted, so Freeze comes last.
	const Json some = run(client, "project.revert",
		{{"deleteNewFiles", true}, {"files", {created.front(), created.back(), utf8(copied)}}});
	CHECK(some.at("deleted") == Json::array({created.front(), created.back()}));
	CHECK(some.at("failed").empty());
	CHECK(!fs::exists(fs::u8path(created.front())));
	CHECK(!fs::exists(fs::u8path(created.back())));
	CHECK(fs::exists(fs::u8path(created.at(1))));
	CHECK(fs::exists(copied));

	// Without files, every new one.
	const Json again =
		finished(run(client, "audioFile.import", {{"files", {utf8(converted)}}, {"convert", true}}).at("job"));
	CHECK(again.at("job").is_null());
	const std::vector<std::string> latest = newFiles(client);
	REQUIRE(latest.size() == 1);
	const Json rest = run(client, "project.revert", {{"deleteNewFiles", true}});
	CHECK(rest.at("deleted").get<std::vector<std::string>>() == latest);
	CHECK(!fs::exists(fs::u8path(latest.front())));
	CHECK(fs::exists(converted));
}

TEST_CASE("a job that writes several files lists all of them as new, also those written before a save while it runs",
	"[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	const fs::path folder = dir.path() / "Song";
	fs::create_directories(folder);
	run(client, "project.save", {{"path", utf8(folder / "Song.dawproject")}});
	const fs::path one = writeSilence(dir.path() / "one.wav", 44100);
	const fs::path two = writeSilence(dir.path() / "two.wav", 44100);

	// Held once the second converted file is there, so that the first one is complete.
	std::promise<void> reached;
	std::promise<void> release;
	std::shared_future<void> released = release.get_future().share();
	std::atomic<bool> held{false};
	engine.setJobProgressHook(
		[&](uint64_t, const std::string& kind)
		{
			if (kind == "audioFile.import" && fs::exists(folder / "Audio" / "two.wav") && !held.exchange(true))
			{
				reached.set_value();
				released.wait_for(std::chrono::seconds(30));
			}
		});
	const Json job = run(client, "audioFile.import", {{"files", {utf8(one), utf8(two)}}, {"convert", true}}).at("job");
	const bool there = reached.get_future().wait_for(std::chrono::seconds(30)) == std::future_status::ready;
	const Result saved = client.call("project.save", Json::object());
	release.set_value();
	const Json done = test::waitForJob(client, job.at("id").get<uint64_t>());
	engine.setJobProgressHook({});
	REQUIRE(there);
	REQUIRE(saved.ok());
	REQUIRE(done.at("state") == "done");

	CHECK(newFiles(client) ==
		std::vector<std::string>{utf8(folder / "Audio" / "one.wav"), utf8(folder / "Audio" / "two.wav")});
}

TEST_CASE("project.close leaves an empty project without a file, saving a preview first when the user setting asks",
	"[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice",
		{{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}, {"captureSeconds", 10}});
	const fs::path file = dir.path() / "Song.dawproject";
	const ObjectId media = run(client, "media.add", {{"path", utf8(writeSilence(dir.path() / "silence.wav"))}})
							   .at("media")
							   .at("id")
							   .get<ObjectId>();
	const ObjectId clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	const ObjectId track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}})
							   .at("track")
							   .at("id")
							   .get<ObjectId>();
	run(client, "audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 4800}});
	run(client, "project.save", {{"path", utf8(file)}});

	const auto closed = [&client](bool preview)
	{
		CHECK(run(client, "project.close").at("previewSaved") == preview);
		CHECK(trackCount(client) == 0);
		CHECK(run(client, "project.location").at("file").is_null());
		CHECK(!modified(client));
	};
	const auto hasPreview = [&client, &file]
	{
		run(client, "project.load", {{"path", utf8(file)}});
		return run(client, "project.preview").at("available").get<bool>();
	};

	closed(false); // the setting is off
	CHECK(!hasPreview());
	run(client, "settings.set", {{"key", "project.createPreviewWhenClosing"}, {"value", true}});

	// Unsaved changes are discarded, as project.new does: the file stays as it was saved.
	run(client, "track.add", {{"type", "midi"}});
	const std::string saved = test::readText(file);
	closed(false);
	CHECK(test::readText(file) == saved);

	CHECK(!hasPreview());
	closed(true);
	CHECK(hasPreview());
	CHECK(trackCount(client) == 1);

	closed(true);
	closed(false); // a project without a file has nowhere to keep one

	// It stops a playing preview and the test signal.
	run(client, "project.load", {{"path", utf8(file)}});
	run(client, "project.playPreview", {{"file", utf8(file)}});
	run(client, "audio.testSignal", {{"enabled", true}});
	CHECK(run(client, "project.preview").at("playing") == true);
	CHECK(run(client, "audio.get").at("testSignal").at("playing") == true);
	run(client, "project.close");
	CHECK(run(client, "project.preview").at("playing") == false);
	CHECK(run(client, "audio.get").at("testSignal").at("playing") == false);

	// A project that misses a file it uses isn't written: saving it would drop the copy that its file embeds.
	run(client, "project.load", {{"path", utf8(file)}});
	const std::string used = run(client, "project.get").at("media").at(0).at("path").get<std::string>();
	REQUIRE(fs::remove(fs::u8path(used)));
	const std::string before = test::readText(file);
	closed(false);
	CHECK(test::readText(file) == before);
}

TEST_CASE("a project whose GNUbase data can't be read opens with a warning, and saving it keeps a copy of its file",
	"[integration]")
{
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	const fs::path copy = dir.path() / "Song original.dawproject";
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000}, {"blockSize", 64}, {"outputChannels", 2}});
	const ObjectId media = run(client, "media.add", {{"path", utf8(writeSilence(dir.path() / "silence.wav"))}})
							   .at("media")
							   .at("id")
							   .get<ObjectId>();
	const ObjectId clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	const ObjectId track =
		run(client, "track.add", {{"type", "audio"}, {"name", "Vocals"}, {"timeBase", "linear"}, {"channels", 2}})
			.at("track")
			.at("id")
			.get<ObjectId>();
	run(client, "audioEvent.add", {{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 4800}});
	run(client, "project.save", {{"path", utf8(file)}});
	CHECK(run(client, "project.load", {{"path", utf8(file)}}).at("warnings").empty());

	std::map<std::string, std::string> entries = test::readZip(utf8(file));
	Json extension = Json::parse(entries.at("gnubase.json"));
	std::string reason;
	SECTION("a value that the loader refuses")
	{
		extension.at("project").at("channels").at(0)["pan"] = 5.0;
		entries["gnubase.json"] = extension.dump();
		reason = "pan must be a number";
	}
	SECTION("a damaged entry")
	{
		entries["gnubase.json"].resize(entries["gnubase.json"].size() / 2);
		reason = "can't be read";
	}
	SECTION("an unknown format")
	{
		extension["format"] = 99;
		entries["gnubase.json"] = extension.dump();
		reason = "format 99";
	}
	SECTION("a project.xml that another application changed")
	{
		entries["project.xml"] += "<!-- edited -->";
		reason = "Another application changed the file";
	}
	test::writeZip(utf8(file), entries);
	const std::string original = test::readText(file);
	const auto load = [&client, &file, &reason]
	{
		const Json warnings = run(client, "project.load", {{"path", utf8(file)}}).at("warnings");
		REQUIRE(warnings.size() == 1);
		CHECK_THAT(warnings.at(0).get<std::string>(), ContainsSubstring(reason));
		CHECK_THAT(warnings.at(0).get<std::string>(), ContainsSubstring("keeps a copy"));
		CHECK(run(client, "project.location").at("warnings") == warnings);
		CHECK(trackCount(client) == 1); // from project.xml
	};
	load();

	// The preview that closing the project makes isn't saved over the file, though it could be made.
	run(client, "project.createPreview");
	load();
	run(client, "settings.set", {{"key", "project.createPreviewWhenClosing"}, {"value", true}});
	CHECK(run(client, "project.close").at("previewSaved") == false);
	CHECK(run(client, "project.location").at("warnings").empty());
	CHECK(test::readText(file) == original);
	CHECK(!fs::exists(copy));

	// Neither a new version nor a save as another file touches it.
	load();
	CHECK(run(client, "project.saveNewVersion").at("file") == utf8(dir.path() / "Song-01.dawproject"));
	load();
	CHECK(run(client, "project.save", {{"path", utf8(dir.path() / "Other.dawproject")}}).at("original").is_null());
	CHECK(test::readText(file) == original);
	CHECK(!fs::exists(copy));

	// The first save over it keeps a copy, the next one doesn't.
	load();
	CHECK(run(client, "project.save").at("original") == utf8(copy));
	CHECK(test::readText(copy) == original);
	CHECK(run(client, "project.location").at("warnings").empty());
	CHECK(run(client, "project.save").at("original").is_null());
	CHECK(run(client, "project.load", {{"path", utf8(file)}}).at("warnings").empty());
	CHECK(run(client, "project.save").at("original").is_null());
	CHECK(!fs::exists(dir.path() / "Song original-2.dawproject"));

	// A copy that is there already stays.
	test::writeZip(utf8(file), entries);
	load();
	CHECK(run(client, "project.save", {{"path", utf8(file)}}).at("original") ==
		utf8(dir.path() / "Song original-2.dawproject"));
	CHECK(test::readText(copy) == original);
}

TEST_CASE("a template whose GNUbase data can't be read opens with a warning", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "track.add", {{"type", "audio"}});
	run(client, "project.saveTemplate", {{"name", "Band"}});
	run(client, "project.new", {{"template", "Band"}});
	CHECK(run(client, "project.location").at("warnings").empty());

	const fs::path file = dir.path() / "settings" / "Project Templates" / "Band.dawproject";
	std::map<std::string, std::string> entries = test::readZip(utf8(file));
	entries.at("gnubase.json") = "{";
	test::writeZip(utf8(file), entries);
	std::mutex mutex;
	Json announced;
	const Listener listener(engine,
		[&](const Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "project.reset")
				announced = event.data.at("warnings");
		});
	run(client, "project.new", {{"template", "Band"}});
	CHECK(trackCount(client) == 1); // from project.xml
	const Json location = run(client, "project.location");
	CHECK(location.at("file").is_null());
	REQUIRE(location.at("warnings").size() == 1);
	CHECK_THAT(location.at("warnings").at(0).get<std::string>(), ContainsSubstring("can't be read"));
	CHECK_THAT(location.at("warnings").at(0).get<std::string>(), !ContainsSubstring("keeps a copy"));
	{
		const std::scoped_lock lock(mutex);
		CHECK(announced == location.at("warnings"));
	}

	run(client, "project.new");
	CHECK(run(client, "project.location").at("warnings").empty());
}

TEST_CASE("opening a project whose GNUbase data can't be read shows why in a dialog", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	app.call("track.add", {{"type", "audio"}});
	app.call("project.save", {{"path", utf8(file)}});
	std::map<std::string, std::string> entries = test::readZip(utf8(file));
	entries["gnubase.json"] = "{";
	test::writeZip(utf8(file), entries);

	// Whichever client opened it.
	app.call("project.load", {{"path", utf8(file)}});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#load-warnings-dialog"); }));
	const std::string warning = app.call("project.location").at("warnings").at(0).get<std::string>();
	CHECK_THAT(app.ui().dom(std::nullopt, "#load-warnings-list", 2).dump(), ContainsSubstring("can't be read"));
	CHECK_THAT(warning, ContainsSubstring("can't be read"));
	click(app, "#load-warnings-dialog button[result=ok]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#load-warnings-dialog"); }));

	// Save keeps a copy; opened again, the project has nothing to tell.
	app.keys().run("file.save", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&dir] { return fs::exists(dir.path() / "Song original.dawproject"); }));
	REQUIRE(app.waitUntil([&app] { return app.call("project.location").at("warnings").empty(); }));
	app.call("project.load", {{"path", utf8(file)}});
	settle(app);
	CHECK(!shown(app, "#load-warnings-dialog"));
}

TEST_CASE("File > Close Project asks about unsaved changes and shows the start screen", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	app.call("track.add", {{"type", "audio"}});
	app.call("project.save", {{"path", utf8(file)}});
	const auto tracks = [&app] { return app.call("project.get").at("tracks").size(); };
	const auto closeStartScreen = [&app]
	{
		click(app, "#start-screen button[result=cancel]");
		REQUIRE(app.waitUntil([&app] { return !shown(app, "#start-screen"); }));
	};

	// A clean project closes without a question.
	fileMenu(app, "file.close");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	CHECK(question(app) == nullptr);
	CHECK(location(app).is_null());
	CHECK(tracks() == 0);
	closeStartScreen();

	// A modified one asks first. Cancel keeps the project and its changes; Discard closes it.
	app.call("project.load", {{"path", utf8(file)}});
	app.call("track.add", {{"type", "audio"}});
	app.keys().run("file.close", Json::object(), app.main(), nullptr);
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return question(app) == nullptr; }));
	settle(app);
	CHECK(!shown(app, "#start-screen"));
	CHECK(tracks() == 2);
	CHECK(app.call("project.revision").at("modified") == true);

	app.ui().key(std::nullopt, "Mod+W");
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	CHECK(tracks() == 0);
	CHECK(location(app).is_null());
	closeStartScreen();

	// From a panel's own window it asks there, as Open and Quit do, and the start screen opens in the main window.
	const gnubase::ui::WindowId panel = panelWindow(app).id();
	app.call("track.add", {{"type", "audio"}});
	app.ui().key(panel, "Mod+W");
	REQUIRE(app.waitUntil(
		[&app, panel] { return app.ui().dom(panel, "#discard-changes-dialog", 0).at("elements").size() == 1; }));
	app.ui().click(panel, {"#discard-changes", 0, std::nullopt}, gnubase::ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&app] { return shown(app, "#start-screen"); }));
	CHECK(tracks() == 0);
	closeStartScreen();

	// Without Open Hub When Closing Projects (reference manual p. 125) the empty project is all that is left.
	app.call("settings.set", {{"key", "hub.openWhenClosingProjects"}, {"value", false}});
	app.call("project.load", {{"path", utf8(file)}});
	app.keys().run("file.close", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return tracks() == 0 && app.appUi().binding().waiting() == 0; }));
	CHECK(location(app).is_null());
	CHECK(!shown(app, "#start-screen"));
}

TEST_CASE("Revert asks whether to delete or keep new audio files only when there are some", "[ui]")
{
	test::UiApp app({900, 640});
	app.appUi().showProject();
	const test::TempDir dir;
	const fs::path file = dir.path() / "Song.dawproject";
	app.call("project.save", {{"path", utf8(file)}});
	const auto revert = [&app] { app.keys().run("file.revert", Json::object(), app.main(), nullptr); };
	const auto tracks = [&app] { return app.call("project.get").at("tracks").size(); };

	// Without new files, the unsaved changes question is all.
	app.call("track.add", {{"type", "audio"}});
	revert();
	click(app, "#discard-changes");
	REQUIRE(app.waitUntil([&tracks] { return tracks() == 0; }));
	settle(app);
	CHECK(!shown(app, "#revert-files-dialog"));

	// A file from outside the project folder, added with a copy into its media folder: a new file.
	const test::TempDir elsewhere;
	const fs::path original = writeSilence(elsewhere.path() / "take.wav");
	const auto copy = [&app, &original]
	{
		app.call("media.add", {{"path", utf8(original)}, {"copy", true}});
		REQUIRE(app.waitUntil(
			[&app]
			{
				const Json jobs = app.call("job.list").at("jobs");
				return std::none_of(
					jobs.begin(), jobs.end(), [](const Json& job) { return job.at("state") == "running"; });
			}));
	};
	const fs::path take = dir.path() / "Audio" / "take.wav";
	const auto change = [&]
	{
		app.call("track.add", {{"type", "audio"}});
		copy();
		REQUIRE(fs::exists(take));
		revert();
		click(app, "#discard-changes");
		REQUIRE(app.waitUntil([&app] { return shown(app, "#revert-files-dialog"); }));
	};

	// Cancel in the unsaved changes question leaves the project and its new files.
	app.call("track.add", {{"type", "audio"}});
	copy();
	revert();
	click(app, "#discard-changes-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return question(app) == nullptr; }));
	settle(app);
	CHECK(!shown(app, "#revert-files-dialog"));
	CHECK(tracks() == 1);
	CHECK(fs::exists(take));
	app.call("project.save");
	fs::remove(take);
	app.call("project.revert");

	// Cancel in the question about the new files does too.
	app.call("project.save");
	change();
	click(app, "#revert-files-dialog button[result=cancel]");
	REQUIRE(app.waitUntil([&app] { return !shown(app, "#revert-files-dialog"); }));
	settle(app);
	CHECK(fs::exists(take));

	// Keep reverts and leaves the file.
	const size_t saved = tracks() - 1;
	revert();
	click(app, "#discard-changes");
	click(app, "#revert-files-dialog button[result=keep]");
	REQUIRE(app.waitUntil([&tracks, saved] { return tracks() == saved; }));
	CHECK(fs::exists(take));

	// Delete reverts and removes the files that the question named, not one that became new while it was open.
	fs::remove(take);
	change();
	const fs::path later = dir.path() / "Audio" / "take-2.wav";
	copy();
	REQUIRE(fs::exists(later));
	click(app, "#revert-files-dialog button[result=delete]");
	REQUIRE(app.waitUntil([&tracks, &take, saved] { return tracks() == saved && !fs::exists(take); }));
	settle(app);
	CHECK(fs::exists(later));
}
