// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

// The reference application's project file: a RIFF-like container of sections, each one a ROOT chunk that names the
// section and its root class plus an ARCH chunk holding an object graph whose objects refer to each other by byte
// offset. docs/cpr-format.md describes the format; this reads it, down to the parts and notes of the arrangement. What
// nothing here knows is a project: sections, classes and fields keep the format's own names, and turning them into
// tracks, parts and notes of a Project is a step of its own.
namespace gnubase::engine::cpr
{
	class Error : public std::runtime_error
	{
	public:
		using std::runtime_error::runtime_error;
	};

	// The two widths the container comes in. Files written from 14 on may use either, so which one it is comes from the
	// magic, never from the application version.
	enum class Container : std::uint8_t
	{
		Riff, // "RIFF": u32 sizes and 4-byte object tags
		Rif2  // "RIF2": u64 sizes and 8-byte object tags
	};

	struct Chunk
	{
		std::string name;
		std::size_t offset = 0; // of the payload, in the file
		std::size_t size = 0;
	};

	// One record of an ARCH payload, at the level the graph lists them: a definition's own fields and the records
	// nested in them are inside its body.
	struct Record
	{
		enum class Kind : std::uint8_t
		{
			Definition, // tag -1: the class, its version, and its first instance as the body
			BaseClass,  // tag -2: a base class declaration, no body
			Instance    // tag 0x80..|offset: another instance of the class defined at that offset of this ARCH payload
		};

		Kind kind = Kind::Definition;
		std::string className;          // what this record names, or the class an instance belongs to when known
		std::uint16_t classVersion = 0; // of the class, on Definition and BaseClass
		std::size_t offset = 0;         // of the record, relative to the start of its ARCH payload
		std::size_t bodyOffset = 0;     // in the file
		std::size_t bodySize = 0;
		std::size_t definition = 0; // of an instance, the offset its tag refers to; 0 otherwise
		// The records found inside this one's body, in file order, and in their own children likewise. A body is a mix
		// of the class's own fields and nested records, so these are found by scanning for tags, exactly as the format
		// intends; a class's fields are what lies between them.
		std::vector<Record> children;

		// The first child of that class, or nullptr. The class names are the format's, so a caller asks for them.
		const Record* child(const std::string& className) const;
		// The children of that class, in file order.
		std::vector<const Record*> childrenOf(const std::string& className) const;
	};

	// A section: what its ROOT chunk names, and the top-level records of its ARCH payload in file order.
	struct Section
	{
		std::string name;      // "Arrangement1"
		std::string rootClass; // "PArrangement"
		std::size_t archOffset = 0;
		std::size_t archSize = 0;
		std::vector<Record> records;
		// The class definitions of every body of the section, by their offset in its ARCH payload: an instance names
		// the class it is one of this way.
		std::map<std::size_t, std::string> definitions;
	};

	// The version block: what wrote the file. The application name is the vendor's product name, which the naming
	// rules keep out of ours, so callers should not persist it.
	struct Version
	{
		std::string application;
		std::string version;   // "Version 14.0.5"
		std::string buildDate; // "Oct 28 2024"
		std::uint32_t build = 0;
		// Written from 5.x on only; the pre-5 form of the block ends after the build number.
		std::optional<std::string> platform; // "WIN32" or "WIN64"
		std::optional<std::string> encoding; // "UTF-8"
		std::optional<std::string> locale;   // "de", "us"
	};

	struct Document
	{
		Container container = Container::Riff;
		std::string kind;                // "NUND", the container's payload kind
		std::vector<std::uint8_t> bytes; // the whole file, which bodies are offsets into
		std::vector<Chunk> chunks;
		std::vector<Section> sections;
		std::optional<Version> version; // absent when the file has no readable version block

		// A string of this format at a file offset: u32 length that includes the terminating NUL, then optionally a
		// UTF-8 BOM after it, which is stripped as well. `end`, when given, receives the offset just past the string.
		std::string readString(std::size_t offset, std::size_t* end = nullptr) const;

		// The section of that name, or nullptr. "Arrangement1" holds the arrangement.
		const Section* findSection(const std::string& name) const;
	};

	// What opens a list: a MIDI part's event list ("MMidiPart") or a track list ("MListNode"). Both start with the
	// name and a u32 that says which of the two it is.
	struct ListHeader
	{
		enum class Kind : std::uint8_t
		{
			EventList, // "MMidiPart": the two document ids and the event count, then the events
			TrackList, // "MListNode": a 1.0, a zero and a u16 count, then that many records
		};

		std::string name;
		Kind kind = Kind::EventList;
		std::uint64_t firstId = 0;  // EventList only
		std::uint64_t secondId = 0; // EventList only
		std::uint32_t count = 0;    // events, or records, that follow
		std::size_t children = 0;   // file offset where they begin
	};

	ListHeader readListHeader(const Document& document, const Record& record);

	// One property of an event: four raw bytes that name it, a type, and a value.
	struct EventProperty
	{
		std::string tag;
		std::uint16_t type = 0; // 1 integer, 4 double, 8 string
		std::uint64_t integer = 0;
		double number = 0;
		std::string text;
	};

	struct MidiEvent
	{
		std::uint8_t status = 0; // note on 0x90, off 0x80, controller 0xB0, program change 0xC0, ...
		double position = 0;     // ticks from the part's start
		std::uint8_t channel = 0;
		std::uint8_t data1 = 0;  // key, controller or program number
		std::uint8_t data2 = 0;  // velocity or value
		std::uint16_t flags = 0; // bit 0x0002 is muted
		std::vector<EventProperty> properties;
		double duration = 0;              // notes only
		std::uint8_t releaseVelocity = 0; // notes only
		std::vector<std::uint8_t> sysex;  // system exclusive only
	};

	struct MidiPart
	{
		std::string name;
		std::uint32_t eventCount = 0;
		std::vector<MidiEvent> events;
		// False when the stream stopped at an event this reader does not decode: a property of a type it does not know,
		// or an object where an event should be that is not laid out as the format says. `events` then holds what came
		// before. Score objects (status 0) are skipped, so they do not stop a part.
		bool complete = false;
	};

	MidiPart readMidiPart(const Document& document, const Record& record);

	struct TempoPoint
	{
		double secondsPerBeat = 0; // 60 / BPM
		double seconds = 0;        // when it starts
		double ticks = 0;          // the same moment on the tick grid
		std::uint16_t curve = 0;   // 0 step, 1 ramp
	};

	struct TempoTrack
	{
		std::vector<TempoPoint> points;
		float fixedTempo = 0;   // the inactive fixed tempo, in BPM
		std::uint16_t mode = 0; // 1: the fixed tempo overrides the points
	};

	TempoTrack readTempoTrack(const Document& document, const Record& record);

	struct SignaturePoint
	{
		std::uint32_t ticks = 0;
		std::uint16_t numerator = 0;
		std::uint16_t denominator = 0;
	};

	std::vector<SignaturePoint> readSignatureTrack(const Document& document, const Record& record);

	// A timeline event that holds a part: where it starts, its length, and where in the part's own content it begins,
	// all in ticks (480 per quarter).
	struct TimelineEvent
	{
		double start = 0;
		double length = 0;
		double offset = 0;
	};

	TimelineEvent readTimelineEvent(const Document& document, const Record& record);

	// A part of a track, with the notes it holds.
	struct ArrangedPart
	{
		TimelineEvent span;
		MidiPart content;
	};

	// A track of the project's track list. A folder track holds the tracks that are in it.
	struct ArrangedTrack
	{
		enum class Kind : std::uint8_t
		{
			Midi,
			Instrument,
			Audio,
			Folder,
			// Not a track of its own: the conductor's, which holds the project's tempo, time signatures, markers,
			// chords and the like.
			Conductor,
			// A track class this reader does not know, or a record that only looks like one.
			Other,
		};

		std::string name;
		Kind kind = Kind::Other;
		std::string className;             // the format's own name for the track, which says what it holds
		std::vector<ArrangedTrack> tracks; // a folder track's tracks, in file order
		// The parts a track holds, as indices into Arrangement::parts, in file order. A track's body encloses the
		// parts on it - the folder's do not count, since a folder track holds none - so the parts of a project come
		// with the track that owns them.
		std::vector<std::size_t> parts;
	};

	// The musical content of a project file: its parts and notes, the track list they hang from, and its tempo and
	// time signatures. Every part of the arrangement is in `parts`, in file order, and the track that holds it names
	// it in its own `parts`; the arrangement of an older file may hold parts that no track of the list does.
	struct Arrangement
	{
		std::vector<ArrangedTrack> tracks;      // the track list, folders with the tracks inside them
		std::vector<ArrangedPart> parts;        // every MIDI part of the arrangement, in file order
		std::vector<TempoPoint> tempo;          // of the tempo track, in file order
		std::vector<SignaturePoint> signatures; // of the time signature track, in file order
		std::size_t audioEvents = 0;            // audio events, whose clips this reader does not decode
		std::size_t undecodedParts = 0;         // parts that stopped early or did not decode at all
		// Parts that no track of the list encloses: an 11.0 file writes runs of them at the level of the track list,
		// between two tracks (section 9 of docs/cpr-format.md), and nothing says which track they are on.
		std::size_t unownedParts = 0;
	};

	// Reads the arrangement of a document: the track list below the arrangement record, each track with its parts and
	// their notes, and the tempo and time signatures of the project. Throws Error for a document without them.
	Arrangement readArrangement(const Document& document);

	// Reads a file, or bytes already in memory (`name` only labels errors). Throws Error on anything that does not add
	// up: an unknown magic, a chunk or a body that runs past its parent, a record that is not a definition, a base
	// class or an instance. Names of files are used as they are, never resolved.
	Document readFile(const std::string& path);
	Document readBytes(std::vector<std::uint8_t> bytes, const std::string& name = {});
}
