// SPDX-License-Identifier: GPL-3.0-or-later
// cprFile.import: another application's project file (.cpr) as tracks, parts, notes and controllers of this project,
// and the mapping that turns the file's arrangement into them. docs/cpr-format.md describes the format.
#include "engine/cpr/cpr.h"
#include "engine/document/cprconvert.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/cprfile.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <utility>

using namespace gnubase::engine;
namespace cprfixture = gnubase::test::cprfixture;
namespace test = gnubase::test;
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

	std::string dataFile(const std::string& name)
	{
		return (std::filesystem::path(GNUBASE_TEST_DATA_DIR) / "cpr" / name).u8string();
	}

	// By value, not by reference: a reference the caller holds into a list it passed as a temporary is what
	// -Wdangling-reference is about, and a test needs no more than the copy.
	Json find(const Json& list, const char* key, const Json& value)
	{
		const auto found =
			std::find_if(list.begin(), list.end(), [key, &value](const Json& item) { return item.at(key) == value; });
		INFO("no item with " << key << " " << value.dump());
		REQUIRE(found != list.end());
		return *found;
	}

	// A folder track with two tracks in it, each with one part: three tracks, two parts, three notes.
	cprfixture::Spec folderSpec()
	{
		cprfixture::Spec spec;
		cprfixture::Track folder;
		folder.name = "Drums";
		folder.folder = true;
		cprfixture::Track kick;
		kick.name = "Kick";
		kick.parts.push_back(cprfixture::Part{"Verse", 0, 1920, 0, {{36, 100, 0, 0, 120}}, {}});
		cprfixture::Track snare;
		snare.name = "Snare";
		snare.parts.push_back(cprfixture::Part{"Verse", 0, 1920, 0, {{38, 100, 0, 0, 120}, {38, 90, 0, 480, 120}}, {}});
		folder.tracks.push_back(kick);
		folder.tracks.push_back(snare);
		spec.tracks.push_back(folder);
		return spec;
	}
}

TEST_CASE("the ticks of a project file become the engine's ticks", "[unit][cpr]")
{
	// The file counts 480 ticks to the quarter note, the engine 1,720,320: a bar of 4/4 is 1,920 there and 6,881,280
	// here.
	CHECK(cprconvert::toTicks(0.0) == 0);
	CHECK(cprconvert::toTicks(480.0) == gnubase::time::g_ticksPerQuarter);
	CHECK(cprconvert::toTicks(1920.0) == 4 * gnubase::time::g_ticksPerQuarter);
	CHECK(cprconvert::toTicks(120.0) == gnubase::time::g_ticksPerQuarter / 4);
}

TEST_CASE("the arrangement of a project file maps to tracks, parts and notes", "[unit][cpr]")
{
	const cpr::Document document = cpr::readFile(dataFile("cpr-2.2-midi.cpr"));
	const cprconvert::Content content = cprconvert::convert(cpr::readArrangement(document));

	// A MIDI track, and a folder that holds a folder with two instrument tracks in it.
	REQUIRE(content.tracks.size() == 2);
	CHECK(content.tracks.front().type == TrackType::Midi);
	CHECK(content.tracks.back().type == TrackType::Folder);
	std::size_t tracks = 0;
	std::size_t parts = 0;
	std::size_t notes = 0;
	const std::function<void(const std::vector<cprconvert::Track>&)> count =
		[&](const std::vector<cprconvert::Track>& list)
	{
		for (const cprconvert::Track& track : list)
		{
			++tracks;
			parts += track.parts.size();
			for (const cprconvert::Part& part : track.parts)
			{
				notes += part.notes.size();
				for (const Note& note : part.notes)
				{
					CHECK(note.position >= 0);
					CHECK(note.position < part.length);
					CHECK(note.length > 0);
					CHECK(note.channel == 0);
				}
			}
			count(track.tracks);
		}
	};
	count(content.tracks);
	CHECK(tracks == 5);
	CHECK(parts == 1);
	CHECK(notes == 32);
	CHECK(content.conductorTracks == 0);
	CHECK(content.unknownTracks == 0);
	CHECK(content.incompleteParts == 0);
	REQUIRE(!content.tempo.empty());
	CHECK(content.tempo.front().position == 0);
	CHECK(std::abs(content.tempo.front().bpm - 120.0) < 0.001);
	REQUIRE(!content.signatures.empty());
	CHECK(content.signatures.front().bar == 0);
	CHECK(content.signatures.front().signature.numerator == 4);
	CHECK(content.signatures.front().signature.denominator == 4);
}

TEST_CASE("a folder of a project file keeps its tracks apart", "[unit][cpr]")
{
	const test::TempDir dir;
	cprfixture::write(dir.path() / "folder.cpr", folderSpec());
	const cpr::Document document = cpr::readFile((dir.path() / "folder.cpr").u8string());
	const cprconvert::Content content = cprconvert::convert(cpr::readArrangement(document));

	REQUIRE(content.tracks.size() == 1);
	const cprconvert::Track& folder = content.tracks.front();
	CHECK(folder.type == TrackType::Folder);
	CHECK(folder.name == "Drums");
	CHECK(folder.parts.empty());
	REQUIRE(folder.tracks.size() == 2);
	REQUIRE(folder.tracks.at(0).parts.size() == 1);
	REQUIRE(folder.tracks.at(1).parts.size() == 1);
	CHECK(folder.tracks.at(0).parts.front().notes.size() == 1);
	CHECK(folder.tracks.at(1).parts.front().notes.size() == 2);
	// 480 ticks in the file are a quarter note here.
	CHECK(folder.tracks.at(1).parts.front().notes.at(1).position == gnubase::time::g_ticksPerQuarter);
}

TEST_CASE("cprFile.import brings a project file onto the project as tracks and parts", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const std::string path = (dir.path() / "import.cpr").u8string();
	cprfixture::write(path, folderSpec());

	const Json imported = run(client, "cprFile.import", {{"path", path}});
	REQUIRE(imported.at("tracks").size() == 3);
	REQUIRE(imported.at("parts").size() == 2);
	CHECK(imported.at("warnings").empty());

	const Json project = run(client, "project.get");
	const Json& projectTracks = project.at("tracks");
	const Json& projectParts = project.at("midiParts");
	REQUIRE(projectTracks.size() == 3);
	const Json folder = find(projectTracks, "name", "Drums");
	CHECK(folder.at("type") == "folder");
	const Json kick = find(projectTracks, "name", "Kick");
	CHECK(kick.at("type") == "midi");
	CHECK(kick.at("parent") == folder.at("id"));
	const Json snare = find(projectTracks, "name", "Snare");
	CHECK(snare.at("parent") == folder.at("id"));
	const Json kickPart = find(projectParts, "track", kick.at("id"));
	CHECK(kickPart.at("position") == 0);
	CHECK(kickPart.at("length") == 4 * gnubase::time::g_ticksPerQuarter);
	REQUIRE(kickPart.at("notes").size() == 1);
	CHECK(kickPart.at("notes").at(0).at("pitch") == 36);
	const Json snarePart = find(projectParts, "track", snare.at("id"));
	REQUIRE(snarePart.at("notes").size() == 2);

	// One undo step takes the whole import back.
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("tracks").empty());
}

TEST_CASE("cprFile.import brings a real project file's notes and its tempo", "[integration]")
{
	Engine engine;
	Client client(engine);

	const Json imported = run(client, "cprFile.import", {{"path", dataFile("cpr-2.2-midi.cpr")}});
	REQUIRE(imported.at("parts").size() == 1);
	const Json project = run(client, "project.get");
	const Json& projectParts = project.at("midiParts");
	const Json part = find(projectParts, "id", imported.at("parts").at(0));
	REQUIRE(part.at("notes").size() == 32);
	// The file's 120 BPM in 4/4.
	REQUIRE(!project.at("tempo").empty());
	CHECK(project.at("tempo").at(0).at("bpm") == Catch::Approx(120.0));
	REQUIRE(!project.at("signatures").empty());
	CHECK(project.at("signatures").at(0).at("bar") == 0);
	CHECK(project.at("signatures").at(0).at("numerator") == 4);
	CHECK(project.at("signatures").at(0).at("denominator") == 4);
}

TEST_CASE("cprFile.import refuses a file that is not a project file", "[integration]")
{
	const test::TempDir dir;
	Engine engine;
	Client client(engine);
	const std::filesystem::path path = dir.path() / "notes.txt";
	std::ofstream(path, std::ios::binary) << "not a project file";

	CHECK_THAT(reject(client, "cprFile.import", {{"path", path.u8string()}}), ContainsSubstring("magic"));
	CHECK(run(client, "project.get").at("tracks").empty());
}
