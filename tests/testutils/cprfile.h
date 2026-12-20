// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace gnubase::test
{
	// A project file of the reference application, built byte by byte (docs/cpr-format.md describes the format). Tests
	// use these instead of projects of other people, so that each one is small, carries no private data, and can be
	// wrong in exactly one chosen way.
	namespace cprfixture
	{
		struct Record
		{
			enum class Kind
			{
				Definition, // tag -1, with its first instance as the body
				BaseClass,  // tag -2, no body
				Instance    // tag 0x80..|offset, an instance of an earlier definition of the same class
			};

			Kind kind = Kind::Definition;
			std::string name; // the class, and for an instance the class it instantiates
			std::uint16_t version = 0;
			std::vector<std::uint8_t> body;
			// Added to the length the builder writes for the body, so that a test can make the one mistake a damaged
			// file makes: a body that is longer or shorter than the section holds.
			std::ptrdiff_t bodySizeDelta = 0;
		};

		// One section: what its ROOT chunk names and the records of its ARCH chunk.
		struct Section
		{
			std::string name;      // "Arrangement1"
			std::string rootClass; // "PArrangement"
			std::vector<Record> records;
		};

		struct Spec
		{
			// Which widths: "RIF2" with u64 sizes and 8-byte object tags, or "RIFF" with u32 ones.
			bool wide = true;
			// The 2.x/3.x layout instead of the one from 5.x on: Arrangement1 first, Version last, an opaque
			// FMemoryStream devices section, no Metadata section, and a version block of four fields.
			bool oldLayout = false;
			bool guidSection = false; // the ComputerGuid section that 11+ writes
			bool projectLayouts = true;
			// Whether the strings inside bodies carry the UTF-8 BOM after their NUL. Never true before 5.x.
			bool bom = true;
			// A save that broke off: the last chunk gets a size of 0, which means "to the end of the file".
			bool zeroSizeLastChunk = false;
			// Empty means the sections of `oldLayout`; a test that needs something specific fills this in.
			std::vector<Section> sections;

			// The version block. The application name is the vendor's, which the naming rules keep out of this
			// repository, so a fixture names itself.
			std::string application = "Fixture";
			std::string version = "Version 14.0.5";
			std::string buildDate = "Oct 28 2024";
			std::uint32_t build = 400;
			std::string platform = "WIN64";
			std::string encoding = "UTF-8";
			std::string locale = "us";
		};

		// A string as bodies store them: u32 length including the NUL, the text, the NUL, and with `bom` a UTF-8 BOM.
		std::vector<std::uint8_t> string(const std::string& text, bool bom);

		// The whole file. Throws std::logic_error for a spec that cannot be built, such as an instance of a class no
		// earlier record defines.
		std::vector<std::uint8_t> build(const Spec& spec);

		// Writes build(spec) to `file`.
		void write(const std::filesystem::path& file, const Spec& spec);

		// The sections a spec gets when it names none, so tests can adjust one record and leave the rest alone.
		std::vector<Section> defaultSections(const Spec& spec);
	}
}
