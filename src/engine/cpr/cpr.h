// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

// The reference application's project file: a RIFF-like container of sections, each one a ROOT chunk that names the
// section and its root class plus an ARCH chunk holding an object graph whose objects refer to each other by byte
// offset. docs/cpr-format.md describes the format; this reads it, and the importer in document/ turns it into a
// Project. Nothing here knows about projects: the names of sections, classes and fields are left to the importer.
namespace gnubase::engine::cpr
{
	class Error : public std::runtime_error
	{
	public:
		using std::runtime_error::runtime_error;
	};

	// The two widths the container comes in. Files written from 14 on may use either, so which one it is comes from the
	// magic, never from the application version.
	enum class Container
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
		enum class Kind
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
	};

	// A section: what its ROOT chunk names, and the top-level records of its ARCH payload in file order.
	struct Section
	{
		std::string name;      // "Arrangement1"
		std::string rootClass; // "PArrangement"
		std::size_t archOffset = 0;
		std::size_t archSize = 0;
		std::vector<Record> records;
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

	// Reads a file, or bytes already in memory (`name` only labels errors). Throws Error on anything that does not add
	// up: an unknown magic, a chunk or a body that runs past its parent, a record that is not a definition, a base
	// class or an instance. Names of files are used as they are, never resolved.
	Document readFile(const std::string& path);
	Document readBytes(std::vector<std::uint8_t> bytes, const std::string& name = {});
}
