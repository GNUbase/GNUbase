// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/cpr/cpr.h"
#include "testutils/cprfile.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using gnubase::engine::cpr::Container;
using gnubase::engine::cpr::Document;
using gnubase::engine::cpr::Error;
using gnubase::engine::cpr::ListHeader;
using gnubase::engine::cpr::MidiPart;
using gnubase::engine::cpr::Record;
using gnubase::engine::cpr::TempoTrack;
using gnubase::engine::cpr::Version;
using gnubase::test::cprfixture::Part;
using gnubase::test::cprfixture::Spec;
using gnubase::test::cprfixture::Track;

namespace
{
	Document read(const Spec& spec)
	{
		return gnubase::engine::cpr::readBytes(gnubase::test::cprfixture::build(spec), "fixture");
	}

	std::vector<std::string> sectionNames(const Document& document)
	{
		std::vector<std::string> names;
		names.reserve(document.sections.size());
		for (const auto& section : document.sections)
			names.push_back(section.name);
		return names;
	}

	// The first record of a class anywhere below `record`, depth first.
	const Record* find(const Record& record, const std::string& className)
	{
		for (const Record& child : record.children)
		{
			if (child.className == className)
				return &child;
		}
		for (const Record& child : record.children)
		{
			if (const Record* found = find(child, className))
				return found;
		}
		return nullptr;
	}

	void collect(const Record& record, const std::string& className, std::vector<const Record*>& out)
	{
		for (const Record& child : record.children)
		{
			if (child.className == className)
				out.push_back(&child);
			collect(child, className, out);
		}
	}

	// The track list of a project, which is the object everything musical hangs from.
	const Record* trackListOf(const Document& document)
	{
		const auto* arrangement = document.findSection("Arrangement1");
		if (arrangement == nullptr || arrangement->records.empty())
			return nullptr;
		const Record* trackList = find(arrangement->records.back(), "MTrackList");
		return trackList;
	}

	// Whether any record of `className` below `root` decodes into something `decode` accepts. The tolerant record walk
	// of the reader also takes a field name in a dense blob for a class definition, so a record may carry a class name
	// and still not be an instance of it: then its decode throws, which says "not this class", not "broken file".
	template <typename Decode> bool decodesAny(const Record& root, const std::string& className, Decode decode)
	{
		std::vector<const Record*> records;
		collect(root, className, records);
		return std::any_of(records.begin(), records.end(),
			[&decode](const Record* record)
			{
				try
				{
					return decode(*record);
				}
				// NOLINTNEXTLINE(bugprone-empty-catch): a record of that class which does not decode is not one
				catch (const Error&)
				{
					return false;
				}
			});
	}

	std::string dataFile(const char* name)
	{
		return (std::filesystem::path(GNUBASE_TEST_DATA_DIR) / "cpr" / name).u8string();
	}
}

TEST_CASE("a 64-bit project file walks its chunks", "[unit][cpr]")
{
	Spec spec;
	spec.wide = true;
	spec.guidSection = true;
	const Document document = read(spec);

	CHECK(document.container == Container::Rif2);
	CHECK(document.kind == "NUND");
	// Every section is a ROOT chunk naming it and an ARCH chunk holding its records, so twice as many chunks.
	CHECK(document.chunks.size() == 14);
	CHECK(sectionNames(document) ==
		std::vector<std::string>{
			"Version", "Arrangement1", "ComputerGuid", "Devices", "WindowLayouts", "ProjectLayouts", "Metadata"});
	CHECK(document.findSection("Arrangement1") != nullptr);
	CHECK(document.findSection("Arrangement2") == nullptr);
	CHECK(document.findSection("Arrangement1")->rootClass == "PArrangement");
}

TEST_CASE("a 32-bit project file has the same sections with narrower fields", "[unit][cpr]")
{
	Spec spec;
	spec.wide = false;
	spec.guidSection = true;
	const Document document = read(spec);

	CHECK(document.container == Container::Riff);
	CHECK(document.chunks.size() == 14);
	CHECK(sectionNames(document) ==
		std::vector<std::string>{
			"Version", "Arrangement1", "ComputerGuid", "Devices", "WindowLayouts", "ProjectLayouts", "Metadata"});
	// The same content in both containers, only wider.
	Spec wide;
	wide.guidSection = true;
	CHECK(read(wide).sections.size() == document.sections.size());
}

TEST_CASE("the pre-5 layout puts the arrangement first and the version block last", "[unit][cpr]")
{
	Spec spec;
	spec.wide = false;
	spec.oldLayout = true;
	spec.projectLayouts = true;
	const Document document = read(spec);

	CHECK(sectionNames(document) ==
		std::vector<std::string>{"Arrangement1", "Devices", "WindowLayouts", "ProjectLayouts", "Version"});
	// Before 5.x the devices are one opaque stream, not an attribute tree.
	const auto* devices = document.findSection("Devices");
	REQUIRE(devices != nullptr);
	CHECK(devices->rootClass == "FMemoryStream");

	Spec early;
	early.wide = false;
	early.oldLayout = true;
	early.projectLayouts = false;
	CHECK(sectionNames(read(early)) == std::vector<std::string>{"Arrangement1", "Devices", "WindowLayouts", "Version"});
}

TEST_CASE("a chunk size of zero runs to the end of the file", "[unit][cpr]")
{
	Spec spec;
	spec.wide = true;
	spec.zeroSizeLastChunk = true;
	const Document document = read(spec);

	REQUIRE(!document.sections.empty());
	CHECK(document.sections.back().name == "Metadata");
	// The last section's records still parse, so its size came from the end of the file.
	CHECK_FALSE(document.sections.back().records.empty());
}

TEST_CASE("the version block has eight fields from 5.x on", "[unit][cpr]")
{
	Spec spec;
	spec.wide = true;
	spec.version = "Version 11.0.41";
	spec.buildDate = "Sep 27 2021";
	spec.build = 400;
	spec.platform = "WIN64";
	spec.locale = "us";
	const Document document = read(spec);

	REQUIRE(document.version.has_value());
	const Version version = document.version.value_or(Version{});
	CHECK(version.application == "Fixture");
	CHECK(version.version == "Version 11.0.41");
	CHECK(version.buildDate == "Sep 27 2021");
	CHECK(version.build == 400);
	CHECK(version.platform.value_or("") == "WIN64");
	CHECK(version.encoding.value_or("") == "UTF-8");
	CHECK(version.locale.value_or("") == "us");
}

TEST_CASE("the version block has four fields before 5.x", "[unit][cpr]")
{
	Spec spec;
	spec.wide = false;
	spec.oldLayout = true;
	spec.version = "Version 2.2.0";
	spec.buildDate = "Apr 13 2004";
	spec.build = 220;
	const Document document = read(spec);

	REQUIRE(document.version.has_value());
	const Version version = document.version.value_or(Version{});
	CHECK(version.version == "Version 2.2.0");
	CHECK(version.buildDate == "Apr 13 2004");
	CHECK(version.build == 220);
	// The platform, encoding and locale fields do not exist in this generation.
	CHECK_FALSE(version.platform.has_value());
	CHECK_FALSE(version.encoding.has_value());
	CHECK_FALSE(version.locale.has_value());
}

TEST_CASE("a record chain tells definitions, base classes and instances apart", "[unit][cpr]")
{
	const Document document = read(Spec{});
	const auto* arrangement = document.findSection("Arrangement1");
	REQUIRE(arrangement != nullptr);
	const std::vector<Record>& records = arrangement->records;
	REQUIRE(records.size() == 5);

	CHECK(records[0].kind == Record::Kind::BaseClass);
	CHECK(records[0].className == "GDocument");
	CHECK(records[1].kind == Record::Kind::BaseClass);
	CHECK(records[1].className == "CmObject");

	CHECK(records[2].kind == Record::Kind::Definition);
	CHECK(records[2].className == "PArrangement");
	CHECK(records[2].classVersion == 4);
	CHECK(records[2].bodySize == 0);
	CHECK(records[3].kind == Record::Kind::Definition);
	CHECK(records[3].className == "MRoot");
	CHECK(records[3].classVersion == 7);

	// The instance refers to the definition by its offset in the same ARCH payload, and the class is resolved.
	CHECK(records[4].kind == Record::Kind::Instance);
	CHECK(records[4].definition == records[3].offset);
	CHECK(records[4].className == "MRoot");
	CHECK(records[4].bodySize > 0);
	CHECK(records[4].bodyOffset > records[4].offset);
}

TEST_CASE("a body string drops its NUL and the BOM that may follow it", "[unit][cpr]")
{
	for (const bool bom : {true, false})
	{
		Spec spec;
		spec.bom = bom;
		const Document document = read(spec);
		const auto* version = document.findSection("Version");
		REQUIRE(version != nullptr);
		REQUIRE(!version->records.empty());

		const std::size_t offset = version->records.back().bodyOffset;
		std::size_t end = 0;
		CHECK(document.readString(offset, &end) == "Fixture");
		CHECK(end > offset);
		CHECK(document.readString(end) == "Version 14.0.5");
	}
}

TEST_CASE("the project files of every generation parse", "[unit][cpr]")
{
	struct Fixture
	{
		const char* name;
		Container container;
		const char* version;
		std::size_t sections;
		bool platformFields;
	};

	// Real files, one per generation and container: what the builder above cannot prove, that we read what the
	// reference actually writes. See tests/data/cpr/README.md.
	const Fixture fixtures[] = {
		{"cpr-2.2-midi.cpr", Container::Riff, "Version 2.2.0", 4, false},
		{"cpr-3.1-midi.cpr", Container::Riff, "Version 3.1.1", 5, false},
		{"cpr-5.1.cpr", Container::Riff, "Version 5.1.0", 6, true},
		{"cpr-11-arrangement.cpr", Container::Riff, "Version 11.0.41", 7, true},
		{"cpr-14-64.cpr", Container::Rif2, "Version 14.0.5", 7, true},
	};

	for (const Fixture& fixture : fixtures)
	{
		INFO(fixture.name);
		const auto path = std::filesystem::path(GNUBASE_TEST_DATA_DIR) / "cpr" / fixture.name;
		REQUIRE(std::filesystem::exists(path));
		const Document document = gnubase::engine::cpr::readFile(path.u8string());

		CHECK(document.container == fixture.container);
		CHECK(document.sections.size() == fixture.sections);
		REQUIRE(document.version.has_value());
		const Version version = document.version.value_or(Version{});
		CHECK(version.version == fixture.version);
		// The four-field version block is what tells the two older generations apart.
		CHECK(version.platform.has_value() == fixture.platformFields);

		const auto* arrangement = document.findSection("Arrangement1");
		REQUIRE(arrangement != nullptr);
		CHECK_FALSE(arrangement->records.empty());
		CHECK_FALSE(arrangement->records.front().className.empty());
		// Every section walks to its last byte, or readFile would have thrown.
		for (const auto& section : document.sections)
			CHECK_FALSE(section.records.empty());
	}
}

TEST_CASE("the records of a body are its children", "[unit][cpr]")
{
	Spec spec;
	spec.tracks.push_back({"Drums", {{"Drum Part", 0, 1920, 0, {{36, 100, 0, 0, 120}}, {}}}, false, {}, 0});
	const Document document = read(spec);

	const auto* arrangement = document.findSection("Arrangement1");
	REQUIRE(arrangement != nullptr);
	// The arrangement nests the way a real one does: the arrangement holds the root, the root the track list.
	const Record* root = arrangement->records.back().child("MRoot");
	REQUIRE(root != nullptr);
	const Record* trackList = root->child("MTrackList");
	REQUIRE(trackList != nullptr);
	REQUIRE(trackList->children.size() == 1);

	const Record& track = trackList->children.front();
	CHECK(track.className == "MMidiTrackEvent");
	const Record* list = track.child("MListNode");
	REQUIRE(list != nullptr);
	REQUIRE(list->children.size() == 1);
	CHECK(list->children.front().className == "MMidiPartEvent");
	REQUIRE(list->children.front().children.size() == 1);
	CHECK(list->children.front().children.front().className == "MMidiPart");
	CHECK(list->childrenOf("MMidiPartEvent").size() == 1);
	CHECK(list->child("MMidiPart") == nullptr); // it is a grandchild, not a child
}

TEST_CASE("a track list names the track and counts its parts", "[unit][cpr]")
{
	Spec spec;
	spec.tracks.push_back(
		{"Drums", {Part{"One", 0, 1920, 0, {}, {}}, Part{"Two", 1920, 960, 0, {}, {}}}, false, {}, 0});
	const Document document = read(spec);

	const Record* trackList = trackListOf(document);
	REQUIRE(trackList != nullptr);
	const Record* list = find(*trackList, "MListNode");
	REQUIRE(list != nullptr);
	const ListHeader header = gnubase::engine::cpr::readListHeader(document, *list);

	CHECK(header.name == "Drums");
	CHECK(header.kind == ListHeader::Kind::TrackList);
	CHECK(header.count == 2);
}

TEST_CASE("a part's event list carries the document's two ids", "[unit][cpr]")
{
	Spec spec;
	spec.tracks.push_back({"Drums", {Part{"One", 0, 1920, 0, {{36, 100, 0, 0, 120}}, {}}}, false, {}, 0});
	const Document document = read(spec);

	const Record* trackList = trackListOf(document);
	REQUIRE(trackList != nullptr);
	const Record* part = find(*trackList, "MMidiPart");
	REQUIRE(part != nullptr);
	const ListHeader header = gnubase::engine::cpr::readListHeader(document, *part);

	CHECK(header.kind == ListHeader::Kind::EventList);
	CHECK(header.count == 1);
	// The two ids are the same for every part of a document, which is why they are part of the header.
	CHECK(header.firstId == 610);
	CHECK(header.secondId == 879);
}

TEST_CASE("a MIDI part decodes its notes", "[unit][cpr]")
{
	Spec spec;
	spec.tracks.push_back(
		{"Drums", {{"Fill", 0, 1920, 0, {{36, 100, 0, 0, 120}, {38, 90, 0, 480, 240}}, {}}}, false, {}, 0});
	const Document document = read(spec);

	const Record* trackList = trackListOf(document);
	REQUIRE(trackList != nullptr);
	const Record* part = find(*trackList, "MMidiPart");
	REQUIRE(part != nullptr);
	const MidiPart midi = gnubase::engine::cpr::readMidiPart(document, *part);

	CHECK(midi.name == "Fill");
	CHECK(midi.eventCount == 2);
	REQUIRE(midi.events.size() == 2);
	CHECK(midi.complete);
	CHECK(midi.events[0].status == 0x90);
	CHECK(midi.events[0].channel == 0);
	CHECK(midi.events[0].position == 0.0);
	CHECK(midi.events[0].data1 == 36);
	CHECK(midi.events[0].data2 == 100);
	CHECK(midi.events[0].duration == 120.0);
	CHECK(midi.events[1].data1 == 38);
	CHECK(midi.events[1].data2 == 90);
	CHECK(midi.events[1].position == 480.0);
	CHECK(midi.events[1].duration == 240.0);
}

TEST_CASE("a part without events ends after its header", "[unit][cpr]")
{
	// The declaration byte is absent in that case, the one place the format breaks its own pattern.
	Spec spec;
	spec.tracks.push_back({"Drums", {Part{"Empty", 0, 1920, 0, {}, {}}}, false, {}, 0});
	const Document document = read(spec);

	const Record* trackList = trackListOf(document);
	REQUIRE(trackList != nullptr);
	const Record* part = find(*trackList, "MMidiPart");
	REQUIRE(part != nullptr);
	const MidiPart midi = gnubase::engine::cpr::readMidiPart(document, *part);

	CHECK(midi.name == "Empty");
	CHECK(midi.eventCount == 0);
	CHECK(midi.events.empty());
	CHECK(midi.complete);
}

TEST_CASE("a name reads the same with the BOM inside or after its length", "[unit][cpr]")
{
	// The older writer counts the text and its NUL and puts the BOM after them; 15.x counts all four.
	for (const bool bomInLength : {false, true})
	{
		Spec spec;
		spec.bomInLength = bomInLength;
		spec.tracks.push_back({"Drums", {{"Fill", 0, 1920, 0, {{36, 100, 0, 0, 120}}, {}}}, false, {}, 0});
		const Document document = read(spec);

		const Record* trackList = trackListOf(document);
		REQUIRE(trackList != nullptr);
		const Record* part = find(*trackList, "MMidiPart");
		REQUIRE(part != nullptr);
		CHECK(gnubase::engine::cpr::readMidiPart(document, *part).name == "Fill");
	}
}

TEST_CASE("a part skips an object where an event belongs", "[unit][cpr]")
{
	// 15.x stores score events in the same list as the notes, an object with a status byte of 0 before it.
	Spec spec;
	spec.tracks.push_back({"Strings", {{"Chorus", 0, 1920, 0, {{60, 100, 0, 0, 480}}, {"MScoreEvent"}}}, false, {}, 0});
	const Document document = read(spec);

	const Record* trackList = trackListOf(document);
	REQUIRE(trackList != nullptr);
	const Record* part = find(*trackList, "MMidiPart");
	REQUIRE(part != nullptr);
	const MidiPart midi = gnubase::engine::cpr::readMidiPart(document, *part);

	CHECK(midi.eventCount == 2);
	REQUIRE(midi.events.size() == 1); // the object is not a note
	CHECK(midi.complete);
	CHECK(midi.events.front().data1 == 60);
	CHECK(midi.events.front().duration == 480.0);
}

TEST_CASE("the arrangement of a project comes out as tracks and parts", "[unit][cpr]")
{
	Spec spec;
	spec.tracks.push_back(
		{"Drums", {Part{"Fill", 960, 1920, 0, {{36, 100, 0, 0, 120}, {38, 90, 0, 480, 240}}, {}}}, false, {}, 0});
	const Document document = read(spec);

	const gnubase::engine::cpr::Arrangement arrangement = gnubase::engine::cpr::readArrangement(document);

	REQUIRE(arrangement.tracks.size() == 1);
	CHECK(arrangement.tracks.front().name == "Drums");
	CHECK(arrangement.tracks.front().kind == gnubase::engine::cpr::ArrangedTrack::Kind::Midi);
	REQUIRE(arrangement.parts.size() == 1);
	const gnubase::engine::cpr::ArrangedPart& part = arrangement.parts.front();
	CHECK(part.span.start == 960.0);
	CHECK(part.span.length == 1920.0);
	CHECK(part.span.offset == 0.0);
	CHECK(part.content.name == "Fill");
	REQUIRE(part.content.events.size() == 2);
	CHECK(part.content.events.front().data1 == 36);
	CHECK(part.content.events.back().position == 480.0);
	CHECK(arrangement.undecodedParts == 0);
}

TEST_CASE("a folder track holds the tracks inside it", "[unit][cpr]")
{
	Spec spec;
	Track folder;
	folder.name = "Drums";
	folder.folder = true;
	Track kick;
	kick.name = "Kick";
	kick.parts.push_back(Part{"Verse", 0, 1920, 0, {{36, 100, 0, 0, 120}}, {}});
	folder.tracks.push_back(kick);
	spec.tracks.push_back(folder);
	const Document document = read(spec);

	const gnubase::engine::cpr::Arrangement arrangement = gnubase::engine::cpr::readArrangement(document);

	REQUIRE(arrangement.tracks.size() == 1);
	CHECK(arrangement.tracks.front().kind == gnubase::engine::cpr::ArrangedTrack::Kind::Folder);
	CHECK(arrangement.tracks.front().name == "Drums");
	REQUIRE(arrangement.tracks.front().tracks.size() == 1);
	CHECK(arrangement.tracks.front().tracks.front().name == "Kick");
	CHECK(arrangement.tracks.front().tracks.front().kind == gnubase::engine::cpr::ArrangedTrack::Kind::Midi);
	REQUIRE(arrangement.parts.size() == 1);
	CHECK(arrangement.parts.front().content.events.size() == 1);
}

TEST_CASE("a part belongs to the track that encloses it, not to the folder above it", "[unit][cpr]")
{
	Spec spec;
	Track folder;
	folder.name = "Drums";
	folder.folder = true;
	Track kick;
	kick.name = "Kick";
	kick.parts.push_back(Part{"Verse", 0, 1920, 0, {{36, 100, 0, 0, 120}}, {}});
	Track snare;
	snare.name = "Snare";
	snare.parts.push_back(Part{"Verse", 0, 1920, 0, {{38, 100, 0, 0, 120}, {38, 90, 0, 480, 120}}, {}});
	folder.tracks.push_back(kick);
	folder.tracks.push_back(snare);
	spec.tracks.push_back(folder);
	const Document document = read(spec);

	const gnubase::engine::cpr::Arrangement arrangement = gnubase::engine::cpr::readArrangement(document);

	// The parts are in file order, and each track names its own.
	REQUIRE(arrangement.parts.size() == 2);
	REQUIRE(arrangement.tracks.size() == 1);
	const gnubase::engine::cpr::ArrangedTrack& drumFolder = arrangement.tracks.front();
	CHECK(drumFolder.parts.empty());
	REQUIRE(drumFolder.tracks.size() == 2);
	REQUIRE(drumFolder.tracks.at(0).parts.size() == 1);
	REQUIRE(drumFolder.tracks.at(1).parts.size() == 1);
	CHECK(drumFolder.tracks.at(0).parts.front() == 0);
	CHECK(drumFolder.tracks.at(1).parts.front() == 1);
	CHECK(arrangement.parts.at(0).content.name == "Verse");
	CHECK(arrangement.parts.at(1).content.events.size() == 2);
}

TEST_CASE("an audio track counts its events and holds no parts", "[unit][cpr]")
{
	Spec spec;
	Track audio;
	audio.name = "Vox";
	audio.audioEvents = 2;
	spec.tracks.push_back(audio);
	const Document document = read(spec);

	const gnubase::engine::cpr::Arrangement arrangement = gnubase::engine::cpr::readArrangement(document);

	REQUIRE(arrangement.tracks.size() == 1);
	CHECK(arrangement.tracks.front().kind == gnubase::engine::cpr::ArrangedTrack::Kind::Audio);
	CHECK(arrangement.tracks.front().name == "Vox");
	CHECK(arrangement.audioEvents == 2);
	CHECK(arrangement.parts.empty());
}

TEST_CASE("a list of a kind the format does not have is reported", "[unit][cpr]")
{
	Document document;
	document.bytes = {0, 0, 0, 5, 'T', 'e', 's', 't', 0, 0, 0, 0, 3}; // "Test", then a kind of 3
	Record list;
	list.className = "MListNode";
	list.bodyOffset = 0;
	list.bodySize = document.bytes.size();

	CHECK_THROWS_WITH(gnubase::engine::cpr::readListHeader(document, list), ContainsSubstring("kind 3"));
}

TEST_CASE("a timeline event that ends before its fields is reported", "[unit][cpr]")
{
	Document document;
	document.bytes = {0, 0, 0, 0};
	Record event;
	event.className = "MMidiPartEvent";
	event.bodyOffset = 0;
	event.bodySize = document.bytes.size();

	CHECK_THROWS_WITH(gnubase::engine::cpr::readTimelineEvent(document, event), ContainsSubstring("ends before"));
}

TEST_CASE("the arrangement of an 11.x project holds its parts and notes", "[unit][cpr]")
{
	const Document document = gnubase::engine::cpr::readFile(dataFile("cpr-11-arrangement.cpr"));
	const gnubase::engine::cpr::Arrangement arrangement = gnubase::engine::cpr::readArrangement(document);

	// A folder track and, beside it, the instrument track whose body holds the part. An 11.0 file empties the records
	// that only declare a class, so the two of them are what the list holds.
	REQUIRE(arrangement.tracks.size() == 2);
	REQUIRE(arrangement.parts.size() == 1);
	CHECK(arrangement.tracks.front().kind == gnubase::engine::cpr::ArrangedTrack::Kind::Folder);
	CHECK(arrangement.tracks.back().kind == gnubase::engine::cpr::ArrangedTrack::Kind::Instrument);
	// The part belongs to the track it is enclosed by, and to no other.
	REQUIRE(arrangement.tracks.back().parts.size() == 1);
	CHECK(arrangement.tracks.back().parts.front() == 0);
	CHECK(arrangement.tracks.front().parts.empty());
	CHECK(arrangement.parts.front().content.events.size() == 56);
	CHECK(arrangement.undecodedParts == 0);
	REQUIRE(!arrangement.tempo.empty());
	REQUIRE(!arrangement.signatures.empty());
}

TEST_CASE("the arrangement of a real project holds its parts and notes", "[unit][cpr]")
{
	const Document document = gnubase::engine::cpr::readFile(dataFile("cpr-2.2-midi.cpr"));
	const gnubase::engine::cpr::Arrangement arrangement = gnubase::engine::cpr::readArrangement(document);

	REQUIRE(!arrangement.tracks.empty());
	REQUIRE(!arrangement.parts.empty());
	// The one part of the fixture's single MIDI track, from its 32 events.
	CHECK(arrangement.parts.front().content.eventCount == 32);
	CHECK(arrangement.parts.front().content.events.size() == 32);
	CHECK(arrangement.undecodedParts == 0);
	REQUIRE(!arrangement.tempo.empty());
	CHECK(std::abs((60.0 / arrangement.tempo.front().secondsPerBeat) - 120.0) < 0.001);
	REQUIRE(!arrangement.signatures.empty());
	CHECK(arrangement.signatures.front().numerator == 4);
}

TEST_CASE("tempo and time signature come out of a real project", "[unit][cpr]")
{
	const Document document = gnubase::engine::cpr::readFile(dataFile("cpr-2.2-midi.cpr"));
	const auto* arrangement = document.findSection("Arrangement1");
	REQUIRE(arrangement != nullptr);
	REQUIRE(!arrangement->records.empty());
	const Record& root = arrangement->records.back();
	REQUIRE(root.className == "PArrangement");

	const Record* tempoRecord = find(root, "MTempoTrackEvent");
	REQUIRE(tempoRecord != nullptr);
	const TempoTrack tempo = gnubase::engine::cpr::readTempoTrack(document, *tempoRecord);
	REQUIRE(!tempo.points.empty());
	CHECK(tempo.points.front().ticks == 0.0);
	CHECK(std::abs((60.0 / tempo.points.front().secondsPerBeat) - 120.0) < 0.001);

	const Record* signatureRecord = find(root, "MSignatureTrackEvent");
	REQUIRE(signatureRecord != nullptr);
	const auto signatures = gnubase::engine::cpr::readSignatureTrack(document, *signatureRecord);
	REQUIRE(!signatures.empty());
	CHECK(signatures.front().ticks == 0);
	CHECK(signatures.front().numerator == 4);
	CHECK(signatures.front().denominator == 4);
}

TEST_CASE("every project file of a corpus parses", "[.][cpr][corpus]")
{
	// Opt in with a folder of project files, such as the demos the reference application ships with:
	//   GNUBASE_CPR_CORPUS=/path/to/projects gnubase-tests "[corpus]"
	const char* folder = std::getenv("GNUBASE_CPR_CORPUS");
	if (folder == nullptr || *folder == '\0')
		SKIP("set GNUBASE_CPR_CORPUS to a folder of project files");

	std::size_t found = 0;
	std::size_t decodedParts = 0;
	std::size_t partialParts = 0;
	std::size_t notAPart = 0;
	std::size_t unownedParts = 0;
	std::size_t events = 0;
	std::vector<std::string> failures;
	for (const auto& entry : std::filesystem::recursive_directory_iterator(folder))
	{
		if (!entry.is_regular_file())
			continue;
		const std::string path = entry.path().u8string();
		const std::string extension = entry.path().extension().u8string();
		// macOS leaves a resource fork behind for every file it copies, which is not a project.
		if (extension != ".cpr" && extension != ".bak")
			continue;
		if (path.find("__MACOSX") != std::string::npos)
			continue;
		++found;
		try
		{
			const Document document = gnubase::engine::cpr::readFile(path);
			const auto* arrangement = document.findSection("Arrangement1");
			if (arrangement == nullptr || arrangement->records.empty())
			{
				failures.push_back(entry.path().filename().u8string() + ": no arrangement");
				continue;
			}
			const Record& root = arrangement->records.back();

			// Every part of the track list must decode, and must say so when it does not reach its last event.
			const std::string file = entry.path().filename().u8string();
			std::size_t decodedHere = 0;
			std::vector<const Record*> parts;
			collect(root, "MMidiPart", parts);
			for (const Record* part : parts)
			{
				try
				{
					const MidiPart decoded = gnubase::engine::cpr::readMidiPart(document, *part);
					++decodedHere;
					++decodedParts;
					events += decoded.events.size();
					if (!decoded.complete)
					{
						++partialParts;
						WARN(path << ": part \"" << decoded.name << "\" holds " << decoded.events.size() << " of "
								  << decoded.eventCount << " events");
					}
				}
				catch (const Error&)
				{
					++notAPart;
				}
			}

			// A project that holds part events must decode some parts; an empty one holds none, which is no failure.
			std::vector<const Record*> partEvents;
			collect(root, "MMidiPartEvent", partEvents);
			if (!partEvents.empty() && decodedHere == 0)
				failures.push_back(file + ": " + std::to_string(partEvents.size()) + " part events, none decoded");

			// The tempo and time signature tracks of a project are always there and always hold a first point.
			if (!decodesAny(root, "MTempoTrackEvent", [&](const Record& record)
					{ return !gnubase::engine::cpr::readTempoTrack(document, record).points.empty(); }))
				failures.push_back(file + ": no tempo point");
			if (!decodesAny(root, "MSignatureTrackEvent", [&](const Record& record)
					{ return !gnubase::engine::cpr::readSignatureTrack(document, record).empty(); }))
				failures.push_back(file + ": no signature point");

			// A part hangs from the track whose body encloses it, and from that one only: a project whose parts have
			// no track, or two, is a regression of the walk of the track list.
			const gnubase::engine::cpr::Arrangement mapped = gnubase::engine::cpr::readArrangement(document);
			std::vector<int> owners(mapped.parts.size(), 0);
			std::function<void(const std::vector<gnubase::engine::cpr::ArrangedTrack>&)> countOwners;
			countOwners = [&owners, &countOwners](const std::vector<gnubase::engine::cpr::ArrangedTrack>& tracks)
			{
				for (const gnubase::engine::cpr::ArrangedTrack& track : tracks)
				{
					for (const std::size_t index : track.parts)
						if (index < owners.size())
							++owners.at(index);
					countOwners(track.tracks);
				}
			};
			countOwners(mapped.tracks);
			const auto unowned = std::count(owners.begin(), owners.end(), 0);
			const auto shared = std::count_if(owners.begin(), owners.end(), [](int each) { return each > 1; });
			// An 11.0 file keeps runs of parts at the level of the track list, between two tracks, so a few parts
			// belong to none; a part that two tracks claim, on the other hand, is a bug in the walk.
			if (static_cast<std::size_t>(unowned) != mapped.unownedParts)
				failures.push_back(file + ": " + std::to_string(unowned) +
					" parts belong to no track, the "
					"arrangement counts " +
					std::to_string(mapped.unownedParts));
			if (shared > 0)
				failures.push_back(file + ": " + std::to_string(shared) + " parts belong to more than one track");
			unownedParts += static_cast<std::size_t>(unowned);
		}
		catch (const std::exception& error)
		{
			failures.push_back(entry.path().filename().u8string() + ": " + error.what());
		}
	}

	WARN(found << " project files in " << folder << ", " << decodedParts << " parts with " << events << " events, "
			   << partialParts << " of them read only in part, " << notAPart << " named like a part but not one, "
			   << unownedParts << " on no track");
	// The trees of dense blobs produce a few such records per project; a growing share means a real regression.
	CHECK((notAPart == 0 || notAPart * 10 < decodedParts));
	// An 11.0 file keeps parts of no track at the level of its track list (section 9 of docs/cpr-format.md), so how
	// many there are is a property of the files, not a regression; that the arrangement counts them the same way as
	// this walk does is what the per-file check above holds.
	for (const std::string& failure : failures)
		WARN(failure);
	CHECK(found > 0);
	CHECK(failures.empty());
}

TEST_CASE("a file that is not a project is reported", "[unit][cpr]")
{
	CHECK_THROWS_AS(gnubase::engine::cpr::readBytes({}, "empty"), Error);
	CHECK_THROWS_WITH(gnubase::engine::cpr::readBytes({}, "empty"), ContainsSubstring("too short"));
	CHECK_THROWS_WITH(
		gnubase::engine::cpr::readBytes({'n', 'o', 'p', 'e', 0, 0, 0, 8}, "nope"), ContainsSubstring("neither"));
	CHECK_THROWS_AS(gnubase::engine::cpr::readFile("no-such-file.cpr"), Error);
}

TEST_CASE("a truncated project file is reported, not guessed at", "[unit][cpr]")
{
	Spec spec;
	spec.wide = true;
	std::vector<std::uint8_t> bytes = gnubase::test::cprfixture::build(spec);
	REQUIRE_NOTHROW(gnubase::engine::cpr::readBytes(bytes));

	for (const std::size_t cut : {bytes.size() - 8, bytes.size() / 2, bytes.size() / 8})
	{
		std::vector<std::uint8_t> truncated(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(cut));
		INFO("truncated to " << cut << " of " << bytes.size() << " bytes");
		CHECK_THROWS_AS(gnubase::engine::cpr::readBytes(std::move(truncated), "truncated"), Error);
	}
}

TEST_CASE("a chunk name that is not text is reported", "[unit][cpr]")
{
	Spec spec;
	spec.wide = false;
	std::vector<std::uint8_t> bytes = gnubase::test::cprfixture::build(spec);
	// The first chunk of a 32-bit file starts right after the 12-byte header.
	REQUIRE(bytes.size() > 16);
	bytes[12] = 0x00;
	CHECK_THROWS_WITH(gnubase::engine::cpr::readBytes(bytes, "bad name"), ContainsSubstring("printable"));
}

TEST_CASE("a record whose body runs past its section is reported", "[unit][cpr]")
{
	Spec spec;
	spec.wide = true;
	gnubase::test::cprfixture::Section section;
	section.name = "Arrangement1";
	section.rootClass = "PArrangement";
	gnubase::test::cprfixture::Record record;
	record.name = "PArrangement";
	record.body = gnubase::test::cprfixture::string("short", spec.bom);
	record.bodySizeDelta = 64; // a damaged file: the length announces more than the section holds
	section.records.push_back(record);
	spec.sections.push_back(section);

	CHECK_THROWS_WITH(read(spec), ContainsSubstring("runs past its section"));
}

TEST_CASE("a tag that is neither a definition nor an instance is reported", "[unit][cpr]")
{
	Spec spec;
	spec.wide = false;
	gnubase::test::cprfixture::Section section;
	section.name = "Arrangement1";
	section.rootClass = "PArrangement";
	gnubase::test::cprfixture::Record record;
	record.kind = gnubase::test::cprfixture::Record::Kind::Definition;
	record.name = "PArrangement";
	section.records.push_back(record);
	spec.sections.push_back(section);

	std::vector<std::uint8_t> bytes = gnubase::test::cprfixture::build(spec);
	// The ARCH payload of the only section: find it and clear the tag's high bit, which an instance needs.
	const std::string marker = "ARCH";
	const auto found = std::search(bytes.begin(), bytes.end(), marker.begin(), marker.end());
	REQUIRE(found != bytes.end());
	const std::size_t arch = static_cast<std::size_t>(found - bytes.begin());
	REQUIRE(bytes.size() > arch + 4 + 4 + 4);
	// 0x0FFFFFF0: the high bit an instance would need is clear, and it is neither -1 nor -2.
	bytes[arch + 8] = 0x0F;
	bytes[arch + 9] = 0xFF;
	bytes[arch + 10] = 0xFF;
	bytes[arch + 11] = 0xF0;

	CHECK_THROWS_WITH(gnubase::engine::cpr::readBytes(bytes, "bad tag"), ContainsSubstring("neither"));
}
