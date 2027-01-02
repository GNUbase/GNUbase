// SPDX-License-Identifier: GPL-3.0-or-later
#include "testutils/cprfile.h"

#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <utility>

namespace gnubase::test::cprfixture
{
	namespace
	{
		using Bytes = std::vector<std::uint8_t>;

		void append(Bytes& to, const Bytes& what)
		{
			to.insert(to.end(), what.begin(), what.end());
		}

		void append(Bytes& to, const std::string& text)
		{
			to.insert(to.end(), text.begin(), text.end());
		}

		void appendNumber(Bytes& to, std::uint64_t value, std::size_t width)
		{
			for (std::size_t i = 0; i < width; ++i)
				to.push_back(static_cast<std::uint8_t>(value >> (8 * (width - 1 - i))));
		}

		std::uint64_t allOnes(std::size_t width)
		{
			return width == 8 ? ~static_cast<std::uint64_t>(0) : static_cast<std::uint64_t>(0xFFFFFFFF);
		}

		// The length a record announces for its body, which a spec can make wrong on purpose.
		std::uint64_t bodySize(const Record& record)
		{
			const auto size = static_cast<std::ptrdiff_t>(record.body.size()) + record.bodySizeDelta;
			return size > 0 ? static_cast<std::uint64_t>(size) : 0;
		}

		// A record's name: u32 length including the NUL, the name, the NUL. Unlike the strings inside bodies, a class
		// name carries no BOM in any file seen.
		void appendName(Bytes& to, const std::string& name)
		{
			appendNumber(to, name.size() + 1, 4);
			append(to, name);
			to.push_back(0);
		}

		// The ARCH payload of one section. An instance's tag holds the offset of its class's definition in this same
		// payload, so the definitions are tracked while writing.
		Bytes archPayload(const std::vector<Record>& records, std::size_t width)
		{
			Bytes payload;
			std::map<std::string, std::size_t> definitions;
			for (const Record& record : records)
			{
				switch (record.kind)
				{
				case Record::Kind::Definition:
				{
					// A parent's fields come first, its children after them, and the announced length covers both.
					const Bytes children = archPayload(record.children, width);
					definitions[record.name] = payload.size();
					appendNumber(payload, allOnes(width), width);
					appendName(payload, record.name);
					appendNumber(payload, record.version, 2);
					appendNumber(payload, bodySize(record) + children.size(), width);
					append(payload, record.body);
					append(payload, children);
					break;
				}
				case Record::Kind::BaseClass:
					appendNumber(payload, allOnes(width) - 1, width);
					appendName(payload, record.name);
					appendNumber(payload, record.version, 2);
					break;
				case Record::Kind::Instance:
				{
					const auto definition = definitions.find(record.name);
					if (definition == definitions.end())
						throw std::logic_error("cprfixture: instance of \"" + record.name + "\" before its definition");
					const std::uint64_t tag = (static_cast<std::uint64_t>(1) << ((width * 8) - 1)) | definition->second;
					appendNumber(payload, tag, width);
					appendNumber(payload, bodySize(record), width);
					append(payload, record.body);
					break;
				}
				}
			}
			return payload;
		}

		// A ROOT payload: the section's name and its root class, length-prefixed, with no NUL between them.
		Bytes rootPayload(const Section& section)
		{
			Bytes payload;
			for (const std::string& name : {section.name, section.rootClass})
			{
				appendNumber(payload, name.size(), 4);
				append(payload, name);
			}
			return payload;
		}

		void appendChunk(Bytes& file, const std::string& name, const Bytes& payload, std::size_t width, bool zeroSize)
		{
			append(file, name);
			appendNumber(file, zeroSize ? 0 : payload.size(), width);
			append(file, payload);
		}

		Bytes appVersionBody(const Spec& spec)
		{
			Bytes body;
			append(body, string(spec.application, false));
			append(body, string(spec.version, false));
			append(body, string(spec.buildDate, false));
			appendNumber(body, spec.build, 4);
			if (!spec.oldLayout)
			{
				append(body, string(spec.platform, false));
				append(body, string("", false)); // unused, empty in every file seen
				append(body, string(spec.encoding, false));
				append(body, string(spec.locale, false));
			}
			return body;
		}

		Section withRecords(std::string name, std::string rootClass, std::vector<Record> records)
		{
			Section section;
			section.name = std::move(name);
			section.rootClass = std::move(rootClass);
			section.records = std::move(records);
			return section;
		}

		Record definition(std::string name, std::uint16_t version, Bytes body = {})
		{
			Record record;
			record.kind = Record::Kind::Definition;
			record.name = std::move(name);
			record.version = version;
			record.body = std::move(body);
			return record;
		}

		Record baseClass(std::string name, std::uint16_t version = 0)
		{
			Record record;
			record.kind = Record::Kind::BaseClass;
			record.name = std::move(name);
			record.version = version;
			return record;
		}

		Record instance(std::string name, Bytes body = {})
		{
			Record record;
			record.kind = Record::Kind::Instance;
			record.name = std::move(name);
			record.body = std::move(body);
			return record;
		}

		// A big-endian f64, which is how the format stores positions, lengths and durations.
		void appendReal(Bytes& to, double value)
		{
			std::uint64_t bits = 0;
			std::memcpy(&bits, &value, sizeof bits);
			for (std::size_t i = 0; i < 8; ++i)
				to.push_back(static_cast<std::uint8_t>(bits >> (8 * (7 - i))));
		}

		// The header an event list and a MIDI part share: a zero, the two document ids, and how many entries follow.
		// What opens a part's event list: a zero, the two ids every part of a document carries, and the event count.
		Bytes listHeader(std::size_t width, std::uint32_t count)
		{
			Bytes header;
			appendNumber(header, 0, 4);
			appendNumber(header, 610, width);
			appendNumber(header, 879, width);
			appendNumber(header, count, 4);
			return header;
		}

		// What opens a track list: a one, 1.0, a zero, and the record count as a u16.
		Bytes trackListHeader(std::uint32_t count)
		{
			Bytes header;
			appendNumber(header, 1, 4);
			appendReal(header, 1.0);
			appendNumber(header, 0, 4);
			appendNumber(header, count, 2);
			return header;
		}

		// A part: its name, that header, no class declarations, then its notes as event records.
		Bytes midiPartBody(const Part& part, std::size_t width, bool bom, bool bomInLength)
		{
			Bytes body = string(part.name, bom, bomInLength);
			append(body, listHeader(width, static_cast<std::uint32_t>(part.notes.size() + part.objects.size())));
			// A part with no events has no declaration byte at all: its body ends after the header.
			if (!part.notes.empty())
				body.push_back(0); // no class declarations: this part declares nothing
			for (const Note& note : part.notes)
			{
				body.push_back(0x90); // note on
				appendReal(body, note.position);
				body.push_back(note.channel);
				body.push_back(note.key);
				body.push_back(note.velocity);
				appendNumber(body, 0, 2); // flags
				appendNumber(body, 0, 2); // reserved
				appendNumber(body, 0, 2); // no properties
				appendReal(body, note.duration);
				for (int i = 0; i < 16; ++i)
					body.push_back(0);
				body.push_back(0); // release velocity
			}
			// An object in the event list: a status byte of 0, then the object with its own body.
			for (const std::string& object : part.objects)
			{
				body.push_back(0);
				appendNumber(body, width == 8 ? ~static_cast<std::uint64_t>(0) : 0xFFFFFFFF, width); // the -1 tag
				Bytes name(object.begin(), object.end());
				name.push_back(0); // this name is NUL-terminated, without a BOM
				appendNumber(body, static_cast<std::uint32_t>(name.size()), 4);
				body.insert(body.end(), name.begin(), name.end());
				appendNumber(body, 1, 2); // version
				const Bytes payload(8, 0);
				appendNumber(body, static_cast<std::uint32_t>(payload.size()), width);
				body.insert(body.end(), payload.begin(), payload.end());
			}
			return body;
		}

		// The event list of a track: its name, the track list header, its parts or its audio events.
		Record eventList(const Track& track, std::size_t width, bool bom, bool bomInLength)
		{
			Record list = definition("MListNode", 6);
			list.body = string(track.name, bom, bomInLength);
			append(list.body, trackListHeader(static_cast<std::uint32_t>(track.parts.size() + track.audioEvents)));
			for (const Part& part : track.parts)
			{
				Record event = definition("MMidiPartEvent", 2);
				appendNumber(event.body, 0, 2); // the u16 every timeline event starts with
				appendReal(event.body, part.start);
				appendReal(event.body, part.length);
				appendReal(event.body, part.offset);
				event.children.push_back(definition("MMidiPart", 2, midiPartBody(part, width, bom, bomInLength)));
				list.children.push_back(std::move(event));
			}
			for (int i = 0; i < track.audioEvents; ++i)
			{
				Record event = definition("MAudioEvent", 6);
				appendNumber(event.body, 0, 2); // the u16 every timeline event starts with
				appendReal(event.body, i * 1920);
				appendReal(event.body, 1920);
				appendReal(event.body, 0);
				list.children.push_back(std::move(event));
			}
			return list;
		}

		// One track: the timeline event that holds it, and inside that its event list. A folder track holds a track
		// list of its own instead, the way a real project nests.
		Record listNode(const Track& track, std::size_t width, bool bom, bool bomInLength)
		{
			if (track.folder)
			{
				Record nested = definition("MTrackList", 6);
				nested.body = string(track.name, bom, bomInLength);
				append(nested.body, trackListHeader(static_cast<std::uint32_t>(track.tracks.size())));
				for (const Track& child : track.tracks)
					nested.children.push_back(listNode(child, width, bom, bomInLength));
				Record folder = definition("MFolderTrack", 6);
				appendNumber(folder.body, 0, 2); // the u16 every timeline event starts with
				appendReal(folder.body, 0);
				appendReal(folder.body, 0);
				appendReal(folder.body, 0);
				folder.children.push_back(std::move(nested));
				return folder;
			}
			Record trackEvent = definition(track.audioEvents > 0 ? "MAudioTrackEvent" : "MMidiTrackEvent", 2);
			appendNumber(trackEvent.body, 0, 2); // the u16 every timeline event starts with
			appendReal(trackEvent.body, 0);
			appendReal(trackEvent.body, 0);
			appendReal(trackEvent.body, 0);
			trackEvent.children.push_back(eventList(track, width, bom, bomInLength));
			return trackEvent;
		}
	}

	// `bomInLength` covers the UTF-8 BOM with the length, the way 15.x writes some names; the older form counts the
	// text and its NUL and puts the BOM after them.
	Bytes string(const std::string& text, bool bom, bool bomInLength)
	{
		Bytes bytes;
		appendNumber(bytes, text.size() + 1 + (bom && bomInLength ? 3 : 0), 4);
		append(bytes, text);
		bytes.push_back(0);
		if (bom)
		{
			bytes.push_back(0xEF);
			bytes.push_back(0xBB);
			bytes.push_back(0xBF);
		}
		return bytes;
	}

	std::vector<Section> defaultSections(const Spec& spec)
	{
		std::vector<Section> sections;
		const Bytes blob = string("fixture", spec.bom, spec.bomInLength);
		const std::size_t width = spec.wide ? 8 : 4;

		// Without tracks the arrangement is flat, which is all the record layer needs. With tracks it nests the way a
		// real one does: the arrangement holds the root, which holds the track list, which holds one list per track.
		std::vector<Record> arrangementRecords{baseClass("GDocument"), baseClass("CmObject")};
		if (spec.tracks.empty())
		{
			arrangementRecords.push_back(definition("PArrangement", 4));
			arrangementRecords.push_back(definition("MRoot", 7));
			arrangementRecords.push_back(instance("MRoot", blob));
		}
		else
		{
			Record trackList = definition("MTrackList", 0);
			for (const Track& track : spec.tracks)
				trackList.children.push_back(listNode(track, width, spec.bom, spec.bomInLength));
			Record root = definition("MRoot", 7);
			root.children.push_back(std::move(trackList));
			Record arrangement = definition("PArrangement", 4);
			arrangement.children.push_back(std::move(root));
			arrangementRecords.push_back(std::move(arrangement));
		}
		const Section arrangementSection = withRecords("Arrangement1", "PArrangement", std::move(arrangementRecords));

		const Section version = withRecords(
			"Version", "PAppVersion", {baseClass("CmObject"), definition("PAppVersion", 2, appVersionBody(spec))});
		const Section guid = withRecords("ComputerGuid", "CmString",
			{baseClass("CmObject"), definition("CmString", 0, string("0123456789abcdef0123456789abcdef", false))});
		const Section devices = withRecords("Devices", spec.oldLayout ? "FMemoryStream" : "FAttributes",
			{baseClass("CmObject"), definition(spec.oldLayout ? "FMemoryStream" : "FAttributes", 0, blob)});
		const Section windowLayouts = withRecords(
			"WindowLayouts", "UWindowLayout", {baseClass("CmObject"), definition("UWindowLayout", 0, blob)});
		const Section projectLayouts =
			withRecords("ProjectLayouts", "FAttributes", {baseClass("CmObject"), definition("FAttributes", 0, blob)});
		const Section metadata = withRecords(
			"Metadata", "StMedia::PAttributes", {baseClass("CmObject"), definition("StMedia::PAttributes", 0, blob)});

		if (spec.oldLayout)
		{
			sections.push_back(arrangementSection);
			sections.push_back(devices);
			sections.push_back(windowLayouts);
			if (spec.projectLayouts)
				sections.push_back(projectLayouts);
			sections.push_back(version);
			return sections;
		}

		sections.push_back(version);
		sections.push_back(arrangementSection);
		if (spec.guidSection)
			sections.push_back(guid);
		sections.push_back(devices);
		sections.push_back(windowLayouts);
		if (spec.projectLayouts)
			sections.push_back(projectLayouts);
		sections.push_back(metadata);
		return sections;
	}

	Bytes build(const Spec& spec)
	{
		const std::size_t width = spec.wide ? 8 : 4;
		const std::vector<Section> sections = spec.sections.empty() ? defaultSections(spec) : spec.sections;

		Bytes chunks;
		for (std::size_t i = 0; i < sections.size(); ++i)
		{
			const Section& section = sections[i];
			appendChunk(chunks, "ROOT", rootPayload(section), width, false);
			const bool last = i + 1 == sections.size();
			appendChunk(chunks, "ARCH", archPayload(section.records, width), width, last && spec.zeroSizeLastChunk);
		}

		Bytes file;
		append(file, spec.wide ? "RIF2" : "RIFF");
		appendNumber(file, chunks.size(), width);
		append(file, "NUND");
		append(file, chunks);
		return file;
	}

	void write(const std::filesystem::path& file, const Spec& spec)
	{
		const Bytes bytes = build(spec);
		std::ofstream out(file, std::ios::binary | std::ios::trunc);
		if (!out)
			throw std::runtime_error("cprfixture: cannot write " + file.u8string());
		out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	}
}
