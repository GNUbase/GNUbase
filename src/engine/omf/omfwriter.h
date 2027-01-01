// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

// Writes OMF 2.0 files, or 1.0 ones with firstVersion(), for omfFile.export (#202, docs/features/omf.md): objects of a
// class with named properties, saved as the Bento container that omf::read() reads. Values go into the file in the
// order they were set, followed by the table of contents and the label. References are keys into a list of (key,
// object) pairs that the referencing object holds; with referenceLists that list is an object of its own, named by a
// reference list ID entry before each referencing property's value, as the Bento specification has it (or after the
// object's first value with referenceListAfterValue, an older placement). The other flags choose layouts that files in
// the wild use, for the reader's tests: big-endian values, 8-byte value offsets (TOC codes 7 and 8), reference data
// pairs with the object before the key, the object class after the other properties, and the form of files of 4 GiB or
// more (TOC codes 25 and 26 with 8-byte offsets and lengths, filler bytes and the 48-byte label). The export writes the
// default one.
namespace gnubase::engine::omf
{
	class Writer
	{
	public:
		explicit Writer(bool bigEndian = false, bool referenceLists = false, bool wideOffsets = false,
			bool objectFirst = false, bool classLast = false, bool referenceListAfterValue = false, bool large = false)
			: m_bigEndian(bigEndian), m_referenceLists(referenceLists), m_wideOffsets(wideOffsets),
			  m_objectFirst(objectFirst), m_classLast(classLast), m_referenceListAfterValue(referenceListAfterValue),
			  m_large(large)
		{
		}

		// Writes an OMF 1.0 file: called before the first add(). Its objects have other classes and properties, which
		// are the caller's to choose.
		void firstVersion() { m_firstVersion = true; }

		// A new object of a class (4 letters, such as "SCLP"); returns its number.
		uint32_t add(const char* type);
		void set(uint32_t object, std::string name, std::string type, std::vector<uint8_t> bytes);
		// A value that is a whole file, such as embedded media: save() copies it into the OMF file.
		void setFile(uint32_t object, std::string name, std::string type, std::filesystem::path file);
		// size bytes: 4, or 2 for types such as omfi:Int16 and omfi:FadeType.
		void integer(
			uint32_t object, std::string name, int64_t value, std::string type = "omfi:Int32", size_t size = 4);
		void text(uint32_t object, std::string name, const std::string& value);
		void rate(uint32_t object, std::string name, uint32_t numerator, uint32_t denominator = 1,
			std::string type = "omfi:Rational");
		void uid(uint32_t object, std::string name, uint32_t major, uint32_t minor = 0); // a mob ID: 7, major, minor
		void timeStamp(uint32_t object, std::string name, uint32_t seconds);             // since 1970, in GMT
		void reference(uint32_t object, std::string name, uint32_t target);
		void references(uint32_t object, std::string name, const std::vector<uint32_t>& targets);
		// An OMF 1.0 omfi:MobIndex: mobs (or their media data) by the ID major, first of the pair.
		void mobIndex(uint32_t object, std::string name, uint32_t major,
			const std::vector<std::pair<uint32_t, uint32_t>>& targets);
		std::vector<uint32_t> objects() const; // every one so far
		// Throws Error (omf.h) when a file can't be read or written or the OMF file would be 4 GiB or more; the
		// partly written file is removed.
		void save(const std::filesystem::path& path) const;

	private:
		struct Property
		{
			std::string name;
			std::string type;
			std::vector<uint8_t> bytes;
			std::filesystem::path file; // instead of bytes, if not empty
		};

		std::vector<uint8_t> number(uint64_t value, size_t size) const;
		std::vector<uint8_t> count(size_t references) const;
		std::vector<uint8_t> uidBytes(uint32_t major, uint32_t minor) const;
		uint32_t key(uint32_t object, uint32_t target);

		bool m_bigEndian;
		bool m_referenceLists;
		bool m_wideOffsets;
		bool m_objectFirst;
		bool m_classLast;
		bool m_referenceListAfterValue;
		bool m_large;
		bool m_firstVersion = false;
		std::vector<std::vector<Property>> m_objects;
		std::map<uint32_t, std::map<uint32_t, uint32_t>> m_keys; // by object: target to key
	};
}
