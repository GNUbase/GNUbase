// SPDX-License-Identifier: GPL-3.0-or-later
#include "testutils/cprfile.h"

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
			return width == 8 ? ~std::uint64_t(0) : std::uint64_t(0xFFFFFFFF);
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
					definitions[record.name] = payload.size();
					appendNumber(payload, allOnes(width), width);
					appendName(payload, record.name);
					appendNumber(payload, record.version, 2);
					appendNumber(payload, bodySize(record), width);
					append(payload, record.body);
					break;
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
					const std::uint64_t tag = (std::uint64_t(1) << (width * 8 - 1)) | definition->second;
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
	}

	Bytes string(const std::string& text, bool bom)
	{
		Bytes bytes;
		appendNumber(bytes, text.size() + 1, 4);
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
		const Bytes blob = string("fixture", spec.bom);

		Section arrangement = withRecords("Arrangement1", "PArrangement",
			{baseClass("GDocument"), baseClass("CmObject"), definition("PArrangement", 4), definition("MRoot", 7),
				instance("MRoot", blob)});

		Section version = withRecords(
			"Version", "PAppVersion", {baseClass("CmObject"), definition("PAppVersion", 2, appVersionBody(spec))});
		Section guid = withRecords("ComputerGuid", "CmString",
			{baseClass("CmObject"), definition("CmString", 0, string("0123456789abcdef0123456789abcdef", false))});
		Section devices = withRecords("Devices", spec.oldLayout ? "FMemoryStream" : "FAttributes",
			{baseClass("CmObject"), definition(spec.oldLayout ? "FMemoryStream" : "FAttributes", 0, blob)});
		Section windowLayouts = withRecords(
			"WindowLayouts", "UWindowLayout", {baseClass("CmObject"), definition("UWindowLayout", 0, blob)});
		Section projectLayouts =
			withRecords("ProjectLayouts", "FAttributes", {baseClass("CmObject"), definition("FAttributes", 0, blob)});
		Section metadata = withRecords(
			"Metadata", "StMedia::PAttributes", {baseClass("CmObject"), definition("StMedia::PAttributes", 0, blob)});

		if (spec.oldLayout)
		{
			sections.push_back(arrangement);
			sections.push_back(devices);
			sections.push_back(windowLayouts);
			if (spec.projectLayouts)
				sections.push_back(projectLayouts);
			sections.push_back(version);
			return sections;
		}

		sections.push_back(version);
		sections.push_back(arrangement);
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
