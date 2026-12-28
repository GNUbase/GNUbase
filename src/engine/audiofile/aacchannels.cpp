// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audiofile/aacchannels.h"

#include <algorithm>
#include <initializer_list>
#include <string>
#include <string_view>

namespace gnubase::engine::detail
{
	namespace
	{
		// Reads bits from the first one of a byte on. Past the end it gives zeros and fails.
		class BitReader
		{
		public:
			BitReader(const uint8_t* data, size_t size) : m_data(data), m_bits(size * 8) {}

			uint32_t get(size_t count)
			{
				uint32_t value = 0;
				for (; count > 0; --count, ++m_position)
				{
					value <<= 1U;
					if (m_position < m_bits)
						value |= (static_cast<uint32_t>(m_data[m_position / 8]) >> (7 - (m_position % 8))) & 1U;
				}
				return value;
			}

			void align() { m_position = (m_position + 7) / 8 * 8; }
			size_t position() const { return m_position; }
			size_t size() const { return m_bits; }
			bool failed() const { return m_position > m_bits; }

		private:
			const uint8_t* m_data;
			size_t m_bits;
			size_t m_position = 0;
		};

		// A program config element (ISO/IEC 14496-3, table 4.2), what it says about the channels.
		struct Program
		{
			struct Element
			{
				bool pair = false;
				uint32_t tag = 0;
			};
			std::vector<Element> front;
			std::vector<Element> side;
			std::vector<Element> back;
			std::vector<Element> lfe;
			bool heights = false; // some elements are above or below the listener

			size_t channels() const
			{
				size_t count = lfe.size();
				for (const auto* group : {&front, &side, &back})
					for (const Element& element : *group)
						count += element.pair ? 2 : 1;
				return count;
			}
		};

		// Absent if the data ends in it.
		std::optional<Program> readProgram(BitReader& bits)
		{
			bits.get(4 + 2 + 4); // tag, object type, sample rate
			Program program;
			program.front.resize(bits.get(4));
			program.side.resize(bits.get(4));
			program.back.resize(bits.get(4));
			program.lfe.resize(bits.get(2));
			const size_t dataElements = bits.get(3);
			const size_t couplingElements = bits.get(4);
			if (bits.get(1) != 0) // mono mixdown
				bits.get(4);
			if (bits.get(1) != 0) // stereo mixdown
				bits.get(4);
			if (bits.get(1) != 0) // matrix mixdown
				bits.get(3);
			for (auto* group : {&program.front, &program.side, &program.back})
				for (Program::Element& element : *group)
				{
					element.pair = bits.get(1) != 0;
					element.tag = bits.get(4);
				}
			for (Program::Element& element : program.lfe)
				element.tag = bits.get(4);
			bits.get((4 * dataElements) + (5 * couplingElements));
			bits.align();
			const size_t commentBytes = bits.get(8);
			for (size_t i = 0; i < commentBytes; ++i)
			{
				// A comment that starts so is the height extension of ISO/IEC 14496-3, no text.
				if (bits.get(8) == 0xacU && i == 0)
					program.heights = true;
			}
			return bits.failed() ? std::nullopt : std::optional(program);
		}

		// The tags of the single or the paired elements in the PCE's order, without the LFE ones.
		std::vector<uint32_t> tagsOf(const Program& program, bool pairs)
		{
			std::vector<uint32_t> tags;
			for (const auto* group : {&program.front, &program.side, &program.back})
				for (const Program::Element& element : *group)
					if (element.pair == pairs)
						tags.push_back(element.tag);
			return tags;
		}

		// Whether the PCE says of each element once where it belongs.
		bool tagsDiffer(const Program& program)
		{
			for (const bool pairs : {false, true})
			{
				std::vector<uint32_t> tags = tagsOf(program, pairs);
				std::sort(tags.begin(), tags.end());
				if (std::adjacent_find(tags.begin(), tags.end()) != tags.end())
					return false;
			}
			return true;
		}

		// Whether the blocks have the elements in the PCE's order, as far as the PCE can tell: encoders count the tags
		// up through the block.
		bool inBlockOrder(const Program& program)
		{
			const std::vector<uint32_t> singles = tagsOf(program, false);
			const std::vector<uint32_t> pairs = tagsOf(program, true);
			return std::is_sorted(singles.begin(), singles.end()) && std::is_sorted(pairs.begin(), pairs.end());
		}

		std::string shapeOf(const Program& program)
		{
			std::string shape;
			for (const auto* group : {&program.front, &program.side, &program.back})
			{
				for (const Program::Element& element : *group)
					shape += element.pair ? 'P' : 'S';
				shape += '|';
			}
			return shape + std::to_string(program.lfe.size());
		}

		// The speakers of the channels in the PCE's order.
		//
		// The standard lists the front elements from the center outwards and the back ones towards the center: a single
		// front element, the center, is the first, and a single back one the last, and side elements are pairs.
		// FFmpeg's decoder reads them like that (sniff_channel_order in libavcodec/aac/aacdec.c), and its encoder
		// writes them so after 8.1. Of two front pairs the first is the inner one, and of two back pairs without a side
		// pair the first is the side one.
		//
		// FFmpeg's encoder up to 8.1 stores the channels in WAVE's order instead, cut into singles and pairs however
		// they fall (aac_pce_configs in libavcodec/aacenc.c, the same from 5.1 to 8.1): 5.1 is the front pair L R and
		// the front single C, then LFE as a single side element and Ls Rs as a back pair. A front pair before a
		// single gives those files away, as it is against the standard's order. They keep their order, and the table
		// has the speakers where only one of FFmpeg's layouts has these elements, or only ones that differ in whether
		// the surrounds are called side or back. The rest stay unknown: 6.1, 6.1(back) and 6.1(front) share their
		// elements, 7.0 and 7.0(front) do too, and so do 7.1, 7.1(wide) and 7.1(wide-side).
		std::array<uint32_t, 8> speakersOf(const Program& program)
		{
			constexpr uint32_t l = 0x1;
			constexpr uint32_t r = 0x2;
			constexpr uint32_t c = 0x4;
			constexpr uint32_t lfe = 0x8;
			constexpr uint32_t bl = 0x10;
			constexpr uint32_t br = 0x20;
			constexpr uint32_t flc = 0x40;
			constexpr uint32_t frc = 0x80;
			constexpr uint32_t bc = 0x100;
			constexpr uint32_t sl = 0x200;
			constexpr uint32_t sr = 0x400;

			const size_t channels = program.channels();
			if (channels > 8 || program.heights || !tagsDiffer(program))
				return {};
			const std::string shape = shapeOf(program);
			struct Known
			{
				std::string_view shape; // front|side|back|number of LFE elements
				std::array<uint32_t, 8> speakers;
			};
			constexpr std::array<Known, 10> ffmpegs{{
				{"PS|||0", {l, r, c}},
				{"PS|||1", {l, r, c, lfe}},
				{"PS||S|0", {l, r, c, bc}},
				{"PS|S|S|0", {l, r, c, lfe, bc}},
				{"PS|P||0", {l, r, c, sl, sr}},
				{"PS||P|0", {l, r, c, bl, br}},
				{"PS|S|P|0", {l, r, c, lfe, bl, br}},
				{"PS|P|S|0", {l, r, c, bc, sl, sr}}, // the side pair is Cs and Ls
				{"PS||PS|0", {l, r, c, bl, br, bc}},
				{"PS|P|PS|0", {l, r, c, bl, br, bc, sl, sr}}, // the back pair is Cs and Sl
			}};
			for (const Known& known : ffmpegs)
				if (known.shape == shape)
					return known.speakers;

			std::vector<uint32_t> speakers;
			const auto add = [&speakers](std::initializer_list<uint32_t> bits)
			{ speakers.insert(speakers.end(), bits); };
			const std::string_view text = shape;
			const size_t sideStart = text.find('|') + 1;
			const size_t backStart = text.find('|', sideStart) + 1;
			const size_t lfeStart = text.find('|', backStart) + 1;
			std::string_view front = text.substr(0, sideStart - 1);
			const std::string_view side = text.substr(sideStart, backStart - sideStart - 1);
			std::string_view back = text.substr(backStart, lfeStart - backStart - 1);
			if (!front.empty() && front.front() == 'S')
			{
				add({c});
				front.remove_prefix(1);
			}
			if (front == "PP")
				add({flc, frc, l, r});
			else if (front == "P")
				add({l, r});
			else
				return {};
			if (side == "P")
				add({sl, sr});
			else if (!side.empty())
				return {};
			const bool backCenter = !back.empty() && back.back() == 'S';
			if (backCenter)
				back.remove_suffix(1);
			if (back == "PP" && side.empty())
				add({sl, sr, bl, br});
			else if (back == "P")
				add({bl, br});
			else if (!back.empty())
				return {};
			if (backCenter)
				add({bc});
			if (program.lfe.size() == 1)
				add({lfe});
			else if (!program.lfe.empty())
				return {};
			std::array<uint32_t, 8> result{};
			std::copy(speakers.begin(), speakers.end(), result.begin());
			return result;
		}

		// FAAD2 finds a single element's place in the PCE by its tag, but keeps LFE's tags, which count on their own,
		// in the same list: a single element with the tag of an LFE element goes to LFE's place, where LFE replaces it,
		// and its own place gets the first channel of the block. That is right only if it is the first element.
		bool losesSingle(const Program& program)
		{
			bool first = true;
			for (const auto* group : {&program.front, &program.side, &program.back})
				for (const Program::Element& element : *group)
				{
					if (!first && !element.pair &&
						std::any_of(program.lfe.begin(), program.lfe.end(),
							[&element](const Program::Element& low) { return low.tag == element.tag; }))
						return true;
					first = false;
				}
			return false;
		}

		// The AudioSpecificConfig without its PCE, which is from one bit to another, and with channel configuration 1
		// instead of 0, whose four bits start at configurationAt.
		std::vector<uint8_t> withoutProgram(
			const uint8_t* data, size_t size, size_t configurationAt, size_t programAt, size_t programEnd)
		{
			std::vector<uint8_t> config;
			size_t written = 0;
			BitReader from(data, size);
			while (from.position() < from.size())
			{
				const size_t at = from.position();
				const uint32_t bit = from.get(1) | (at == configurationAt + 3 ? 1U : 0U);
				if (at >= programAt && at < programEnd)
					continue;
				if (written % 8 == 0)
					config.push_back(0);
				config.back() = static_cast<uint8_t>(config.back() | (bit << (7 - (written % 8))));
				++written;
			}
			return config;
		}
	}

	std::optional<AacLayout> aacConfigLayout(const uint8_t* data, size_t size)
	{
		// AudioSpecificConfig and GASpecificConfig (ISO/IEC 14496-3, 1.6.2.1 and 4.4.1), as far as FAAD2 takes them.
		BitReader bits(data, size);
		const auto sampleRate = [&bits]
		{
			if (bits.get(4) == 15)
				bits.get(24);
		};
		uint32_t objectType = bits.get(5);
		sampleRate();
		const size_t configurationAt = bits.position();
		if (bits.get(4) != 0)
			return std::nullopt;
		if (objectType == 5 || objectType == 29) // SBR or parametric stereo: the output's rate, then the core's type
		{
			sampleRate();
			objectType = bits.get(5);
		}
		bits.get(1); // frame length
		if (bits.get(1) != 0)
			bits.get(14); // core coder delay
		bits.get(1);      // extension
		const size_t programAt = bits.position();
		const std::optional<Program> program = readProgram(bits);
		AacLayout layout;
		if (!program)
			return layout;
		layout.channels = program->channels();
		layout.speakers = speakersOf(*program);
		if (losesSingle(*program))
		{
			// Without the PCE and with any channel configuration FAAD2 gives the channels in the block's order, however
			// many there are. The error-resilient types from 17 on have no element ids in their blocks: FAAD2 decodes
			// what the channel configuration says, and refuses 0, which is better than one wrong channel.
			constexpr uint32_t firstResilientType = 17;
			if (objectType < firstResilientType && inBlockOrder(*program))
				layout.decoderConfig = withoutProgram(data, size, configurationAt, programAt, bits.position());
			else
				layout.speakers = {};
		}
		return layout;
	}

	std::optional<AacLayout> adtsLayout(const uint8_t* data, size_t size)
	{
		AacLayout layout;
		if (size < 7)
			return layout;
		const uint32_t configuration = ((data[2] & 1U) << 2U) | (static_cast<uint32_t>(data[3]) >> 6U);
		if (configuration == 7)
		{
			// As FFmpeg's encoder up to 8.1 writes 7.1, and as FAAD2 takes it in MP4 files; the standard has L R as the
			// second pair and none at the sides.
			layout.channels = 8;
			layout.speakers = {0x4, 0x1, 0x2, 0x200, 0x400, 0x10, 0x20, 0x8};
			return layout;
		}
		if (configuration != 0)
			return std::nullopt;
		const size_t header = (data[1] & 1U) != 0 ? 7 : 9;
		if (size < header)
			return layout;
		BitReader bits(data + header, size - header);
		constexpr uint32_t programElement = 5;
		if (bits.get(3) != programElement)
			return layout;
		const std::optional<Program> program = readProgram(bits);
		if (!program)
			return layout;
		layout.channels = program->channels();
		// Here FAAD2 ignores the PCE and gives the channels in the block's order.
		if (inBlockOrder(*program))
			layout.speakers = speakersOf(*program);
		return layout;
	}
}
