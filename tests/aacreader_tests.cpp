// SPDX-License-Identifier: GPL-3.0-or-later
// AAC audio files (#1872): M4A containers and raw ADTS streams decode through AudioFileReader like the other formats,
// without the encoder's delay and padding, and damaged files fail with an error.
//
// The fixtures are a quarter of a second of two sines per channel, encoded with a reference AAC-LC encoder at 96
// kbit/s:
//   ffmpeg -f lavfi -i "aevalsrc=0.4*sin(2*PI*440*t)+0.15*sin(2*PI*2093*t)*sin(2*PI*3*t)|0.3*sin(2*PI*660*t)+
//          0.1*sin(2*PI*3136*t):s=44100:c=stereo:d=0.25" -c:a aac -b:a 96k -aac_pns 0 aac-stereo-44100.m4a
// (mono: the first channel only; 48 kHz: s=48000; .aac: -f adts). Without noise substitution, whose random numbers are
// not the same in every decoder. The .wav files next to them are that encoder's decoder's output as 16-bit files: of an
// M4A file from the start of its edit list, for as long as the quarter second; of the ADTS stream without its first
// block, which FAAD2 doesn't give (see aac-import.md).
// aac-stereo-44100-itunsmpb.m4a is aac-stereo-44100.m4a with the edit list renamed and an iTunSMPB tag that says 1024
// frames of delay and 10000 frames of audio. aac-stereo-44100-fragmented.m4a is aac-stereo-44100.m4a remuxed without
// sample tables in its movie box (-c copy -movflags empty_moov+default_base_moof -frag_duration 100000);
// -fragmented-base.m4a without default_base_moof, so that each fragment header gives the base offset of its data.
// aac-main-44100.aac is 24 blocks of AAC Main, whose blocks predict from the ones before, of four steady sines:
//   ffmpeg -f lavfi -i "aevalsrc=0.4*sin(2*PI*440*t)+0.2*sin(2*PI*2093*t)|0.3*sin(2*PI*660*t)+
//          0.1*sin(2*PI*3136*t):s=44100:c=stereo:d=0.534" -c:a aac -profile:a aac_main -aac_pns 0 -b:a 128k
//          -aac_coder twoloop -aac_pred 1 aac-main-44100.aac
//
// The HE-AAC fixtures (#2864) are the same signal in stereo, encoded with fdk-aac, which signals SBR and parametric
// stereo implicitly: heaac-v1.aac (AOT 5, 48 kbit/s) and heaac-v2.aac (AOT 29, 32 kbit/s), 8 and 9 blocks of 2048
// frames. The .m4a files are these streams remuxed, with what the encoder says it added: heaac-v1.m4a an edit list
// from frame 5058; heaac-v1-itunsmpb.m4a an iTunSMPB tag in frames of the core, half the output rate, as iTunes writes
// it for HE-AAC: 2048 frames of delay, without the 481 of SBR's decoder; heaac-v2.m4a an iTunSMPB tag in output frames.
// Their references are FFmpeg's decoder's output.
// aac-surround-*: surround-speakers.txt in tests/data.
// aac-noise-44100.aac is white noise with FFmpeg's default noise substitution (-b:a 48k).
#include "engine/audiofile/aacchannels.h"
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/channelorder.h"
#include "engine/audiofile/diskstream.h"
#include "engine/dsp/warp.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
namespace test = gnubase::test;
using Catch::Matchers::ContainsSubstring;

namespace
{
	std::string dataFile(const std::string& name)
	{
		return (std::filesystem::path(GNUBASE_TEST_DATA_DIR) / name).u8string();
	}

	test::Audio readAll(AudioFileReader& reader)
	{
		test::Audio audio;
		audio.channels = reader.info().channels;
		audio.sampleRate = static_cast<int>(reader.info().sampleRate);
		const auto channels = static_cast<size_t>(audio.channels);
		std::vector<float> buffer(1000 * channels);
		while (const size_t frames = reader.read(buffer.data(), 1000))
			audio.samples.insert(
				audio.samples.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(frames * channels));
		return audio;
	}

	test::Audio readAll(const std::string& path)
	{
		const auto reader = AudioFileReader::open(path);
		return readAll(*reader);
	}

	std::vector<char> bytesOf(const std::string& path)
	{
		std::ifstream file(std::filesystem::u8path(path), std::ios::binary);
		return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	}

	// Writes bits, the highest first.
	struct BitWriter
	{
		std::vector<uint8_t> bytes;
		size_t position = 0;

		BitWriter& put(uint32_t value, size_t count)
		{
			for (; count > 0; --count, ++position)
			{
				if (position % 8 == 0)
					bytes.push_back(0);
				if (((value >> (count - 1)) & 1U) != 0)
					bytes.back() = static_cast<uint8_t>(bytes.back() | (0x80U >> (position % 8)));
			}
			return *this;
		}
	};

	// Appends a program config element. Each group has an element per letter and tag: S0 is a single one, P1 a pair.
	void putProgram(BitWriter& bits, const std::string& front, const std::string& side, const std::string& back,
		const std::string& lfe, const std::string& comment = "")
	{
		bits.put(0, 4).put(1, 2).put(3, 4); // AAC-LC at 48 kHz
		for (const std::string* group : {&front, &side, &back})
			bits.put(static_cast<uint32_t>(group->size() / 2), 4);
		bits.put(static_cast<uint32_t>(lfe.size() / 2), 2);
		bits.put(1, 3).put(1, 4);                               // a data and a coupling element
		bits.put(1, 1).put(0, 4).put(0, 1).put(1, 1).put(5, 3); // mono and matrix mixdown
		for (const std::string* group : {&front, &side, &back, &lfe})
			for (size_t i = 0; i < group->size(); i += 2)
			{
				if (group != &lfe)
					bits.put((*group)[i] == 'P' ? 1 : 0, 1);
				bits.put(static_cast<uint32_t>((*group)[i + 1] - '0'), 4);
			}
		bits.put(0xf, 4).put(0x1f, 5);
		bits.put(0, (8 - (bits.position % 8)) % 8).put(static_cast<uint32_t>(comment.size()), 8);
		for (const char c : comment)
			bits.put(static_cast<uint8_t>(c), 8);
	}

	// The AudioSpecificConfig of AAC-LC at 48 kHz with this program config element, and FFmpeg's "no SBR" at its end.
	std::vector<uint8_t> configWith(const std::string& front, const std::string& side, const std::string& back,
		const std::string& lfe, const std::string& comment = "")
	{
		BitWriter bits;
		bits.put(2, 5).put(3, 4).put(0, 4).put(0, 3);
		putProgram(bits, front, side, back, lfe, comment);
		bits.put(0x2b7, 11).put(5, 5).put(0, 1);
		return bits.bytes;
	}

	// The layout of a configuration without a channel configuration.
	detail::AacLayout layoutOf(const std::vector<uint8_t>& config)
	{
		const std::optional<detail::AacLayout> layout = detail::aacConfigLayout(config.data(), config.size());
		REQUIRE(layout.has_value());
		return layout.value_or(detail::AacLayout{});
	}

	std::string write(const test::TempDir& dir, const std::string& name, const std::vector<char>& bytes)
	{
		const std::string path = (dir.path() / name).u8string();
		std::ofstream(std::filesystem::u8path(path), std::ios::binary)
			.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
		return path;
	}

	uint32_t readBigEndian(const std::vector<char>& bytes, size_t at)
	{
		return (static_cast<uint32_t>(static_cast<uint8_t>(bytes[at])) << 24U) |
			(static_cast<uint32_t>(static_cast<uint8_t>(bytes[at + 1])) << 16U) |
			(static_cast<uint32_t>(static_cast<uint8_t>(bytes[at + 2])) << 8U) |
			static_cast<uint32_t>(static_cast<uint8_t>(bytes[at + 3]));
	}

	void writeBigEndian(std::vector<char>& bytes, size_t at, uint32_t value)
	{
		bytes[at] = static_cast<char>((value >> 24U) & 0xffU);
		bytes[at + 1] = static_cast<char>((value >> 16U) & 0xffU);
		bytes[at + 2] = static_cast<char>((value >> 8U) & 0xffU);
		bytes[at + 3] = static_cast<char>(value & 0xffU);
	}

	// The offset of a box of the given type among the boxes from begin to end; bytes.size() if there is none.
	size_t boxAt(const std::vector<char>& bytes, size_t begin, size_t end, const char* type)
	{
		size_t at = begin;
		while (at + 8 <= end)
		{
			const uint32_t size = readBigEndian(bytes, at);
			if (size < 8 || size > end - at)
				break;
			if (std::memcmp(bytes.data() + at + 4, type, 4) == 0)
				return at;
			at += size;
		}
		return bytes.size();
	}

	// The offsets of the boxes along a path from the file's start, such as moov, trak, mdia, minf, stbl.
	std::vector<size_t> boxPath(const std::vector<char>& bytes, std::initializer_list<const char*> path)
	{
		std::vector<size_t> offsets;
		size_t begin = 0;
		size_t end = bytes.size();
		for (const char* type : path)
		{
			const size_t box = boxAt(bytes, begin, end, type);
			if (box == bytes.size())
				return {};
			offsets.push_back(box);
			// meta is a full box: four bytes of version and flags precede its children.
			begin = box + (std::string_view(type) == "meta" ? 12 : 8);
			end = box + readBigEndian(bytes, box);
		}
		return offsets;
	}

	struct Fixture
	{
		const char* name;
		const char* reference;
		int channels;
		double sampleRate;
		int64_t frames;
	};

	// The ADTS frames of a fixture several times over: a stream long enough to cross the reader's grid.
	std::string repeated(const test::TempDir& dir, const std::string& name, int times)
	{
		const std::vector<char> once = bytesOf(dataFile(name));
		std::vector<char> bytes;
		for (int i = 0; i < times; ++i)
			bytes.insert(bytes.end(), once.begin(), once.end());
		return write(dir, name, bytes);
	}

	// Gapless: the M4A files decode to the quarter second they were made from, whatever their encoder added. The ADTS
	// stream has no such information and decodes to its 12 blocks of 1024 frames less the first, which no decoder
	// gives complete.
	constexpr std::array<Fixture, 6> g_fixtures{{
		{"aac-mono-44100.m4a", "aac-mono-44100.wav", 1, 44100.0, 11025},
		{"aac-stereo-44100.m4a", "aac-stereo-44100.wav", 2, 44100.0, 11025},
		{"aac-stereo-48000.m4a", "aac-stereo-48000.wav", 2, 48000.0, 12000},
		{"aac-stereo-44100.aac", "aac-stereo-44100-adts.wav", 2, 44100.0, 11264},
		{"aac-stereo-44100-fragmented.m4a", "aac-stereo-44100.wav", 2, 44100.0, 11025},
		{"aac-stereo-44100-fragmented-base.m4a", "aac-stereo-44100.wav", 2, 44100.0, 11025},
	}};
}

TEST_CASE("AAC files in M4A containers and ADTS streams decode to the reference decoder's signal", "[integration]")
{
	for (const Fixture& fixture : g_fixtures)
	{
		INFO(fixture.name);
		const auto reader = AudioFileReader::open(dataFile(fixture.name));
		const AudioFileInfo& info = reader->info();
		CHECK(info.format == AudioFormat::Aac);
		CHECK(info.sampleFormat == SampleFormat::Float32);
		CHECK(info.channels == fixture.channels);
		CHECK(info.sampleRate == fixture.sampleRate);
		CHECK(info.frames == fixture.frames);

		const test::Audio decoded = readAll(*reader);
		CHECK(static_cast<int64_t>(decoded.frames()) == fixture.frames);
		// The reference is a 16-bit file, and another decoder's float rounding adds to its steps.
		const test::AudioDiff diff = test::compareAudio(decoded, readAll(dataFile(fixture.reference)), 5e-4f);
		INFO(diff.report);
		CHECK(diff.equal);
	}
}

TEST_CASE("AAC files give their speakers", "[integration]")
{
	// Absent speakers read as unassigned, which the checks don't take.
	const auto speakersOf = [](const char* name)
	{ return AudioFileReader::open(dataFile(name))->info().channelSpeakers.value_or(std::array<uint32_t, 8>{}); };
	CHECK(speakersOf("aac-mono-44100.m4a")[0] == 0x4U);   // front center
	CHECK(speakersOf("aac-stereo-44100.m4a")[0] == 0x1U); // front left
	CHECK(speakersOf("aac-stereo-44100.m4a")[1] == 0x2U); // front right
	CHECK(speakersOf("aac-surround-51.m4a") == std::array<uint32_t, 8>{1, 2, 4, 8, 0x10, 0x20});
	for (const char* name : {"aac-surround-71.m4a", "aac-surround-71.aac"})
		CHECK(speakersOf(name) == std::array<uint32_t, 8>{1, 2, 4, 8, 0x10, 0x20, 0x200, 0x400});
	// LFE is a side element there, and Ls Rs back ones; FFmpeg calls the surrounds of this 5.1 side ones.
	for (const char* name : {"aac-surround-51-side.m4a", "aac-surround-51-side.aac"})
		CHECK(speakersOf(name) == std::array<uint32_t, 8>{1, 2, 4, 8, 0x10, 0x20});
	CHECK(speakersOf("aac-surround-50-side.m4a") == std::array<uint32_t, 8>{1, 2, 4, 0x200, 0x400});
	CHECK(speakersOf("aac-surround-31.m4a") == std::array<uint32_t, 8>{1, 2, 4, 8});
}

TEST_CASE("the speakers of an AAC stream follow from its program config element (#3117)", "[unit]")
{
	struct Case
	{
		std::array<const char*, 4> groups; // front, side, back, LFE
		size_t channels;
		std::array<uint32_t, 8> speakers; // in the program config element's order
	};
	const std::vector<Case> cases{
		// Center first, the standard's order.
		{{"S0P0", "", "", ""}, 3, {4, 1, 2}},
		{{"S0P0", "", "", "L0"}, 4, {4, 1, 2, 8}},
		{{"S0P0", "", "S1", "L0"}, 5, {4, 1, 2, 0x100, 8}},
		{{"S0P0", "", "P1", "L0"}, 6, {4, 1, 2, 0x10, 0x20, 8}},
		{{"S0P0", "P1", "", "L0"}, 6, {4, 1, 2, 0x200, 0x400, 8}},
		{{"S0P0", "", "P1S1", "L0"}, 7, {4, 1, 2, 0x10, 0x20, 0x100, 8}},
		{{"S0P0", "", "P2P1", ""}, 7, {4, 1, 2, 0x200, 0x400, 0x10, 0x20}},
		{{"S0P0", "P1", "P2", "L0"}, 8, {4, 1, 2, 0x200, 0x400, 0x10, 0x20, 8}},
		{{"S0P0", "", "P1P2S1", ""}, 8, {4, 1, 2, 0x200, 0x400, 0x10, 0x20, 0x100}},
		// Two front pairs, the inner one first.
		{{"S0P0P1", "", "P2", "L0"}, 8, {4, 0x40, 0x80, 1, 2, 0x10, 0x20, 8}},
		{{"P1P0", "P2", "", ""}, 6, {0x40, 0x80, 1, 2, 0x200, 0x400}},
		// No center.
		{{"P0", "", "", "L0"}, 3, {1, 2, 8}},
		{{"P0", "", "P1", ""}, 4, {1, 2, 0x10, 0x20}},
		{{"P0", "P1", "", ""}, 4, {1, 2, 0x200, 0x400}},
		{{"P0", "", "S0", ""}, 3, {1, 2, 0x100}},
		// The pair before the center: FFmpeg's encoder up to 8.1, in WAVE's order.
		{{"P0S0", "", "", ""}, 3, {1, 2, 4}},
		{{"P0S0", "", "", "L0"}, 4, {1, 2, 4, 8}},
		{{"P0S0", "", "S1", ""}, 4, {1, 2, 4, 0x100}},
		{{"P0S0", "S1", "S2", ""}, 5, {1, 2, 4, 8, 0x100}},
		{{"P0S0", "P1", "", ""}, 5, {1, 2, 4, 0x200, 0x400}},
		{{"P0S0", "", "P1", ""}, 5, {1, 2, 4, 0x10, 0x20}},
		{{"P0S0", "S1", "P1", ""}, 6, {1, 2, 4, 8, 0x10, 0x20}},
		{{"P0S0", "P1", "S1", ""}, 6, {1, 2, 4, 0x100, 0x200, 0x400}},
		{{"P0S0", "", "P1S1", ""}, 6, {1, 2, 4, 0x10, 0x20, 0x100}},
		{{"P0S0", "P1", "P2S1", ""}, 8, {1, 2, 4, 0x10, 0x20, 0x100, 0x200, 0x400}},
		// Elements that several of its layouts have.
		{{"P0S0", "S1", "P1S2", ""}, 7, {}},
		{{"P0S0", "P1", "P2", ""}, 7, {}},
		{{"P0S0", "S1", "P1P2", ""}, 8, {}},
		// Nothing that says where they belong.
		{{"S0P0", "S1", "P1", ""}, 6, {}},
		{{"S0S1P0", "", "", ""}, 4, {}},
		{{"P0P1P2", "", "", ""}, 6, {}},
		{{"P0", "P1", "P2P3", ""}, 8, {}},
		{{"P0", "", "S0P1", ""}, 5, {}},
		{{"S0", "", "P0", ""}, 3, {}},
		{{"", "", "P0", "L0"}, 3, {}},
		{{"P0", "", "", "L0L1"}, 4, {}},
		{{"S0P0", "", "P0", "L0"}, 6, {}}, // the same tag twice
		{{"S0P0", "P1", "P2P3", "L0"}, 10, {}},
		{{"", "", "", ""}, 0, {}},
	};
	for (const Case& c : cases)
	{
		const auto [front, side, back, lfe] = c.groups;
		INFO(front << '|' << side << '|' << back << '|' << lfe);
		const std::vector<uint8_t> config = configWith(front, side, back, lfe, "text");
		const detail::AacLayout layout = layoutOf(config);
		CHECK(layout.channels == c.channels);
		CHECK(layout.speakers == c.speakers);
		if (front[0] == 'P' && std::string(front).find('S') != std::string::npos)
			CHECK(detail::waveOrder(layout.speakers, c.channels) == detail::sameOrder(c.channels));
	}

	// Elements above the listener, which a comment of the element says.
	std::vector<uint8_t> config = configWith("S0P0P2", "", "P1", "L0", "\xac\x04\x01");
	const detail::AacLayout high = layoutOf(config);
	CHECK(high.channels == 8);
	CHECK(high.speakers == std::array<uint32_t, 8>{});

	// Cut off anywhere before the end of the element, or of a channel configuration that says the layout.
	config = configWith("P0S0", "S1", "P1", "", "text");
	for (size_t size = 0; size < config.size(); ++size)
	{
		CAPTURE(size);
		const detail::AacLayout layout = layoutOf({config.begin(), config.begin() + static_cast<std::ptrdiff_t>(size)});
		CHECK(layout.channels == (size < config.size() - 3 ? 0 : 6));
	}
	const std::array<uint8_t, 2> stereo{0x11, 0x90};
	CHECK(!detail::aacConfigLayout(stereo.data(), stereo.size()));

	// A sample rate in numbers, HE-AAC and a core coder's delay move the element.
	BitWriter bits;
	bits.put(5, 5).put(15, 4).put(24000, 24).put(0, 4).put(15, 4).put(48000, 24).put(2, 5);
	bits.put(0, 1).put(1, 1).put(100, 14).put(0, 1);
	putProgram(bits, "S0P0", "", "P1", "L0");
	const detail::AacLayout moved = layoutOf(bits.bytes);
	CHECK(moved.speakers == std::array<uint32_t, 8>{4, 1, 2, 0x10, 0x20, 8});
}

TEST_CASE("the decoder gets no program config element with which it would lose a channel (#3117)", "[unit]")
{
	// C and LFE have the same tag, which FAAD2 mixes up if C isn't first.
	const std::vector<uint8_t> config = configWith("P0S0", "", "", "L0", "text");
	const detail::AacLayout layout = layoutOf(config);
	BitWriter expected;
	expected.put(2, 5).put(3, 4).put(1, 4).put(0, 3).put(0x2b7, 11).put(5, 5).put(0, 1);
	REQUIRE(layout.decoderConfig.size() >= expected.bytes.size());
	CHECK(std::equal(expected.bytes.begin(), expected.bytes.end(), layout.decoderConfig.begin()));

	for (const auto& [front, back] : {std::pair{"S0P0", "P1"}, {"P0S1", ""}})
	{
		const std::vector<uint8_t> other = configWith(front, "", back, "L0");
		const detail::AacLayout kept = layoutOf(other);
		CHECK(kept.decoderConfig.empty());
	}

	// Without the element nothing says which of the pairs comes first in the blocks.
	const std::vector<uint8_t> turned = configWith("P1P0", "", "S0", "L0");
	const detail::AacLayout unknown = layoutOf(turned);
	CHECK(unknown.decoderConfig.empty());
	CHECK(unknown.speakers == std::array<uint32_t, 8>{});

	// Error-resilient AAC-LC, whose blocks have no element ids: the decoder keeps its configuration and refuses it.
	std::vector<uint8_t> resilient = config;
	resilient[0] = static_cast<uint8_t>((resilient[0] & 0x07U) | 0x88U); // object type 17 in the upper five bits
	CHECK(layoutOf(resilient).channels == 4);
	CHECK(layoutOf(resilient).decoderConfig.empty());
}

TEST_CASE(
	"an ADTS stream's program config element says its speakers, a damaged one changes nothing (#3117)", "[integration]")
{
	// aac-surround-51.aac, stored as C L R Ls Rs LFE, with channel configuration 0 and this element in its first block.
	const std::vector<char> source = bytesOf(dataFile("aac-surround-51.aac"));
	const test::TempDir dir;
	const auto withElement = [&](const std::vector<uint8_t>& element)
	{
		std::vector<char> bytes;
		for (size_t at = 0; at < source.size();)
		{
			const auto byte = [&](size_t i) { return static_cast<uint32_t>(static_cast<uint8_t>(source[at + i])); };
			const size_t length = ((byte(3) & 3U) << 11U) | (byte(4) << 3U) | (byte(5) >> 5U);
			const std::vector<uint8_t>& added = at == 0 ? element : std::vector<uint8_t>{};
			const size_t newLength = length + added.size();
			const size_t start = bytes.size();
			bytes.insert(bytes.end(), source.begin() + static_cast<std::ptrdiff_t>(at),
				source.begin() + static_cast<std::ptrdiff_t>(at + 7));
			bytes[start + 2] = static_cast<char>(byte(2) & 0xfeU);
			bytes[start + 3] = static_cast<char>((byte(3) & 0x3cU) | (newLength >> 11U));
			bytes[start + 4] = static_cast<char>((newLength >> 3U) & 0xffU);
			bytes[start + 5] = static_cast<char>(((newLength & 7U) << 5U) | (byte(5) & 0x1fU));
			bytes.insert(bytes.end(), added.begin(), added.end());
			bytes.insert(bytes.end(), source.begin() + static_cast<std::ptrdiff_t>(at + 7),
				source.begin() + static_cast<std::ptrdiff_t>(at + length));
			at += length;
		}
		return write(dir, "pce.aac", bytes);
	};
	const auto element = [](const std::string& front, const std::string& back)
	{
		BitWriter bits;
		bits.put(5, 3);
		putProgram(bits, front, "", back, "L0");
		return bits.bytes;
	};
	const test::Audio expected = readAll(dataFile("aac-surround-51.aac"));

	{
		const auto reader = AudioFileReader::open(withElement(element("S0P0", "P1")));
		CHECK(reader->info().channelSpeakers == std::array<uint32_t, 8>{1, 2, 4, 8, 0x10, 0x20});
		CHECK(readAll(*reader).samples == expected.samples);
	}
	// None, one for other channels, and one whose pairs can't be told apart: the channels stay as they are stored.
	for (const std::vector<uint8_t>& other :
		{std::vector<uint8_t>{}, element("S0P0", ""), element("S0P1", "P0"), element("S0P0", "P0")})
	{
		const auto reader = AudioFileReader::open(withElement(other));
		CHECK(!reader->info().channelSpeakers);
		const test::Audio read = readAll(*reader);
		REQUIRE(read.samples.size() == expected.samples.size());
		const std::array<size_t, 6> stored{2, 0, 1, 4, 5, 3};
		size_t wrong = 0;
		for (size_t i = 0; i < read.samples.size(); ++i)
			wrong += read.samples[i] == expected.samples[(i / 6 * 6) + stored.at(i % 6)] ? 0 : 1;
		CHECK(wrong == 0);
	}

	// A frame too short for a header or an element.
	const std::array<uint8_t, 8> frame{0xff, 0xf1, 0x4c, 0x00, 0x01, 0x1f, 0xfc, 0xa0};
	for (size_t size = 0; size <= frame.size(); ++size)
	{
		const detail::AacLayout layout = detail::adtsLayout(frame.data(), size).value_or(detail::AacLayout{1, {}, {}});
		CHECK(layout.channels == 0);
	}
}

TEST_CASE("surround AAC files are read in WAVE's speaker order, not from C on (#3117)", "[integration]")
{
	const std::vector<double> all{0.05, 0.1, 0.15, 0.4, 0.2, 0.25, 0.3, 0.35}; // L R C LFE Ls Rs Sl Sr
	const std::vector<double> without{0.05, 0.1, 0.15, 0.2, 0.25};             // L R C Ls Rs
	// The -side files and 3.1 have a program config element and are stored from L on.
	for (const auto& [name, count] : {std::pair{"aac-surround-51.m4a", 6}, {"aac-surround-51.aac", 6},
			 {"aac-surround-71.m4a", 8}, {"aac-surround-71.aac", 8}, {"aac-surround-51-side.m4a", 6},
			 {"aac-surround-51-side.aac", 6}, {"aac-surround-50-side.m4a", 5}, {"aac-surround-31.m4a", 4}})
	{
		const std::vector<double>& amplitudes = count == 5 ? without : all;
		INFO(name);
		const auto reader = AudioFileReader::open(dataFile(name));
		REQUIRE(reader->info().channels == count);
		const auto channels = static_cast<size_t>(count);
		const test::Audio read = readAll(*reader);
		REQUIRE(read.frames() > 44000);
		for (size_t channel = 0; channel < channels; ++channel)
		{
			INFO("channel " << channel);
			double sum = 0.0;
			for (size_t frame = 4000; frame < 44000; ++frame) // 50 periods
				sum += std::pow(static_cast<double>(read.samples[(frame * channels) + channel]), 2.0);
			CHECK(std::abs(std::sqrt(sum / 20000.0) - amplitudes.at(channel)) < 0.01);
		}

		// A seek and reads of a few frames give the same samples.
		reader->seek(30001);
		std::vector<float> part(3000 * channels);
		REQUIRE(reader->read(part.data(), 7) == 7);
		REQUIRE(reader->read(part.data() + (7 * channels), 2993) == 2993);
		CHECK(
			std::equal(part.begin(), part.end(), read.samples.begin() + static_cast<std::ptrdiff_t>(30001 * channels)));
	}
}

TEST_CASE("an iTunSMPB tag sets the start and the length of a file without an edit list", "[integration]")
{
	const auto reader = AudioFileReader::open(dataFile("aac-stereo-44100-itunsmpb.m4a"));
	CHECK(reader->info().frames == 10000);
	const test::Audio decoded = readAll(*reader);
	REQUIRE(decoded.frames() == 10000);

	// The same signal as the file whose edit list starts after the same 1024 frames, up to where the tag ends it.
	test::Audio expected = readAll(dataFile("aac-stereo-44100.wav"));
	expected.samples.resize(std::size_t{20000});
	const test::AudioDiff diff = test::compareAudio(decoded, expected, 5e-4f);
	INFO(diff.report);
	CHECK(diff.equal);
}

TEST_CASE("HE-AAC and HE-AACv2 decode at the output rate, without the encoder's and SBR's delay", "[integration]")
{
	// The ADTS stream is its 8 blocks less the first; the core-rate iTunSMPB tag counts 5512 frames of audio.
	constexpr std::array<Fixture, 3> fixtures{{
		{"heaac-v1.aac", "heaac-v1-adts.wav", 2, 44100.0, 14336},
		{"heaac-v1.m4a", "heaac-v1.wav", 2, 44100.0, 11025},
		{"heaac-v1-itunsmpb.m4a", "heaac-v1.wav", 2, 44100.0, 11024},
	}};
	for (const Fixture& fixture : fixtures)
	{
		INFO(fixture.name);
		const auto reader = AudioFileReader::open(dataFile(fixture.name));
		CHECK(reader->info().sampleRate == fixture.sampleRate);
		CHECK(reader->info().channels == fixture.channels);
		REQUIRE(reader->info().frames == fixture.frames);

		const test::Audio decoded = readAll(*reader);
		test::Audio expected = readAll(dataFile(fixture.reference));
		expected.samples.resize(decoded.samples.size());
		// SBR's high band is reconstructed, a bit differently in every decoder. A start off by one frame would differ
		// by more.
		const test::AudioDiff diff = test::compareAudio(decoded, expected, 5e-3f);
		INFO(diff.report);
		CHECK(diff.equal);
	}

	// Parametric stereo: the decoders agree on the left channel, but FAAD2 puts less of the right one's signal back
	// than FFmpeg's does, so only the left is compared, by its error's level.
	const auto reader = AudioFileReader::open(dataFile("heaac-v2.m4a"));
	CHECK(reader->info().sampleRate == 44100.0);
	CHECK(reader->info().channels == 2);
	REQUIRE(reader->info().frames == 11025);
	const test::Audio decoded = readAll(*reader);
	const test::Audio expected = readAll(dataFile("heaac-v2.wav"));
	REQUIRE(expected.samples.size() >= decoded.samples.size());
	double error = 0.0;
	for (size_t i = 0; i < decoded.samples.size(); i += 2)
	{
		const double difference = static_cast<double>(decoded.samples[i]) - expected.samples[i];
		error += difference * difference;
	}
	CHECK(std::sqrt(error / 11025.0) < 0.013);

	// The right channel is there, at about FAAD2's level, and is not a copy of the left.
	double right = 0.0;
	double apart = 0.0;
	for (size_t i = 0; i < decoded.samples.size(); i += 2)
	{
		const double sample = decoded.samples[i + 1];
		const double difference = sample - decoded.samples[i];
		right += sample * sample;
		apart += difference * difference;
	}
	INFO("right " << std::sqrt(right / 11025.0) << ", apart from the left " << std::sqrt(apart / 11025.0));
	CHECK(std::sqrt(right / 11025.0) > 0.12);
	CHECK(std::sqrt(right / 11025.0) < 0.18);
	CHECK(std::sqrt(apart / 11025.0) > 0.2);
}

TEST_CASE("a seek gives bit for bit what reading on gives, with noise substitution and SBR", "[integration]")
{
	const test::TempDir dir;
	struct Long
	{
		const char* name;
		int repeats;
		int64_t unitFrames;
	};
	for (const Long& file : {Long{"aac-noise-44100.aac", 50, 1024}, Long{"heaac-v1.aac", 70, 2048},
			 Long{"heaac-v2.aac", 60, 2048}, Long{"aac-main-44100.aac", 50, 1024}})
	{
		INFO(file.name);
		const std::string path = repeated(dir, file.name, file.repeats);
		const test::Audio whole = readAll(path);
		const auto reader = AudioFileReader::open(path);
		const auto channels = static_cast<size_t>(reader->info().channels);
		constexpr size_t count = 4096;
		// The reader's decoder starts anew every 256 blocks: before, across and after that, and back again.
		const int64_t grid = 256 * file.unitFrames;
		for (const int64_t frame :
			{int64_t{30000}, grid - 3000, grid + 5000, (2 * grid) - 100, int64_t{100}, grid - 3000})
		{
			INFO(frame);
			reader->seek(frame);
			std::vector<float> buffer(count * channels);
			REQUIRE(reader->read(buffer.data(), count) == count);
			const auto from =
				whole.samples.begin() + static_cast<std::ptrdiff_t>(static_cast<size_t>(frame) * channels);
			CHECK(std::equal(buffer.begin(), buffer.end(), from));
		}
	}
}

TEST_CASE("a new decoder on the grid loses nothing of HE-AAC", "[integration]")
{
	// The stream repeats every 8 blocks, so the blocks around the one where the decoder starts anew (256) are like
	// those around any other repeat, apart from SBR's noise.
	const test::TempDir dir;
	const test::Audio whole = readAll(repeated(dir, "heaac-v1.aac", 40));
	constexpr size_t block = size_t{2048} * 2;
	REQUIRE(whole.samples.size() > 260 * block);
	float worst = 0.0F;
	for (size_t i = 254 * block; i < 258 * block; ++i)
		worst = std::max(worst, std::abs(whole.samples[i] - whole.samples[i - (80 * block)]));
	CHECK(worst < 5e-3F);
}

TEST_CASE("AAC Main, which predicts from all the output before, is decoded without starting anew", "[integration]")
{
	// The stream repeats every 24 blocks, and the predictors forget: the blocks around the grid's 256 are like those
	// around a repeat before.
	const test::TempDir dir;
	const test::Audio whole = readAll(repeated(dir, "aac-main-44100.aac", 30));
	constexpr size_t block = size_t{1024} * 2;
	REQUIRE(whole.samples.size() > 260 * block);
	float worst = 0.0F;
	for (size_t i = 254 * block; i < 262 * block; ++i)
		worst = std::max(worst, std::abs(whole.samples[i] - whole.samples[i - (96 * block)]));
	INFO(worst);
	CHECK(worst < 5e-4F);
}

TEST_CASE("a fragment that continues another track's data is refused", "[integration]")
{
	// The first fragment with another track's before the audio's, and the audio's without default-base-is-moof (flag
	// 0x020000): neither that nor a base offset says where its data is.
	const test::TempDir dir;
	std::vector<char> bytes = bytesOf(dataFile("aac-stereo-44100-fragmented.m4a"));
	const std::string moof = "moof";
	const std::string tfhd = "tfhd";
	const auto moofAt = std::search(bytes.begin(), bytes.end(), moof.begin(), moof.end()) - bytes.begin();
	const auto tfhdAt = std::search(bytes.begin(), bytes.end(), tfhd.begin(), tfhd.end()) - bytes.begin();
	REQUIRE(tfhdAt < static_cast<std::ptrdiff_t>(bytes.size()));
	bytes[static_cast<size_t>(tfhdAt) + 5] = '\0';
	const std::array<char, 24> other{
		0, 0, 0, 24, 't', 'r', 'a', 'f', 0, 0, 0, 16, 't', 'f', 'h', 'd', 0, 0, 0, 0, 0, 0, 0, 99};
	bytes[static_cast<size_t>(moofAt) - 1] = static_cast<char>(bytes[static_cast<size_t>(moofAt) - 1] + 24);
	bytes.insert(bytes.begin() + moofAt + 4 + 16, other.begin(), other.end()); // after the fragment's mfhd box
	CHECK_THROWS_WITH(
		AudioFileReader::open(write(dir, "continued.m4a", bytes)), ContainsSubstring("continue another track's data"));
}

TEST_CASE("a fragmented MP4 file cut off fails with an error", "[integration]")
{
	const test::TempDir dir;
	std::vector<char> bytes = bytesOf(dataFile("aac-stereo-44100-fragmented.m4a"));
	bytes.resize(3000); // in the second fragment's audio
	CHECK_THROWS_WITH(AudioFileReader::open(write(dir, "cut.m4a", bytes)), ContainsSubstring("cut off"));
}

TEST_CASE("an AAC file reads on where seek says", "[integration]")
{
	for (const Fixture& fixture : g_fixtures)
	{
		INFO(fixture.name);
		const std::string path = dataFile(fixture.name);
		const test::Audio whole = readAll(path);
		const auto reader = AudioFileReader::open(path);
		const auto channels = static_cast<size_t>(fixture.channels);
		// Across block borders, at the start again after reading on, and a few frames from the end.
		for (const int64_t frame : {int64_t{4321}, int64_t{1024}, int64_t{17}, int64_t{0}, fixture.frames - 20})
		{
			INFO(frame);
			reader->seek(frame);
			std::vector<float> buffer(40 * channels);
			REQUIRE(reader->read(buffer.data(), 10) == 10);
			for (size_t i = 0; i < 10 * channels; ++i)
				CHECK(buffer[i] == whole.samples[(static_cast<size_t>(frame) * channels) + i]);
		}
		reader->seek(fixture.frames);
		std::vector<float> buffer(channels);
		CHECK(reader->read(buffer.data(), 1) == 0);
		CHECK_THROWS_AS(reader->seek(fixture.frames + 1), AudioFileError);
	}
}

TEST_CASE("a file cut off or damaged fails with an error, not a crash", "[integration]")
{
	const test::TempDir dir;

	// An M4A file's movie box is at its end: cut anywhere before it, there is none, so nothing says what is in it.
	const std::vector<char> m4a = bytesOf(dataFile("aac-stereo-44100.m4a"));
	for (const size_t size : {size_t{0}, size_t{3}, size_t{8}, size_t{24}, m4a.size() / 2, m4a.size() - 9})
	{
		INFO(size);
		const std::string path = write(dir, "cut.m4a", {m4a.begin(), m4a.begin() + static_cast<std::ptrdiff_t>(size)});
		CHECK_THROWS_AS(AudioFileReader::open(path), AudioFileError);
	}

	// Garbage after a file type box, and a movie box without tracks.
	std::vector<char> garbage(m4a.begin(), m4a.begin() + 24);
	garbage.insert(garbage.end(), 200, '\x5a');
	CHECK_THROWS_AS(AudioFileReader::open(write(dir, "garbage.m4a", garbage)), AudioFileError);
	std::vector<char> noTrack(m4a.begin(), m4a.begin() + 24);
	for (const char byte : {'\0', '\0', '\0', '\x08', 'm', 'o', 'o', 'v'})
		noTrack.push_back(byte);
	CHECK_THROWS_AS(AudioFileReader::open(write(dir, "no-track.m4a", noTrack)), AudioFileError);

	// A configuration the decoder refuses (a channel configuration beyond 7), and descriptors nested deeper than an
	// esds box has them, which a crafted file could nest until the stack overflows.
	const std::string esds = "esds";
	const auto box = std::search(m4a.begin(), m4a.end(), esds.begin(), esds.end());
	REQUIRE(box != m4a.end());
	const std::vector<char> config = {'\x05', '\x80', '\x80', '\x80', '\x05', '\x12', '\x10'};
	const auto configAt = std::search(box, m4a.end(), config.begin(), config.end());
	REQUIRE(configAt != m4a.end());
	std::vector<char> refused = m4a;
	refused[static_cast<size_t>(configAt - m4a.begin()) + 6] = '\x78'; // 15 channels
	CHECK_THROWS_WITH(AudioFileReader::open(write(dir, "refused.m4a", refused)),
		ContainsSubstring("not AAC audio the decoder takes"));
	std::vector<char> nested = m4a;
	const std::vector<char> descriptors = {'\x03', '\x12', '\0', '\x01', '\0', '\x03', '\x0d', '\0', '\x01', '\0',
		'\x03', '\x08', '\0', '\x01', '\0', '\x03', '\x03', '\0', '\x01', '\0'};
	std::copy(descriptors.begin(), descriptors.end(), nested.begin() + (box - m4a.begin()) + 8);
	CHECK_THROWS_WITH(AudioFileReader::open(write(dir, "nested.m4a", nested)), ContainsSubstring("nests too deep"));

	// An ADTS stream cut in the middle of a frame, one with nothing but a header, and one that goes bad half way.
	const std::vector<char> adts = bytesOf(dataFile("aac-stereo-44100.aac"));
	const std::string cut =
		write(dir, "cut.aac", {adts.begin(), adts.begin() + static_cast<std::ptrdiff_t>(adts.size() / 2)});
	CHECK_THROWS_WITH(AudioFileReader::open(cut), ContainsSubstring("cut off"));
	CHECK_THROWS_AS(AudioFileReader::open(write(dir, "header.aac", {adts.begin(), adts.begin() + 7})), AudioFileError);
	std::vector<char> bad = adts;
	const auto first = static_cast<size_t>(((bad[3] & 3) << 11) | ((bad[4] & 0xff) << 3) | ((bad[5] & 0xff) >> 5));
	bad[first] = '\0'; // the second frame has no sync word
	CHECK_THROWS_WITH(AudioFileReader::open(write(dir, "bad.aac", bad)), ContainsSubstring("damaged"));

	// Damage inside the audio data opens and reads, the blocks it hits in whatever way the decoder takes them; the
	// length stays.
	std::vector<char> damaged = m4a;
	std::fill(damaged.begin() + 0x28 + 1500, damaged.begin() + 0x28 + 1800, '\xff'); // the mdat's data starts at 0x28
	const auto reader = AudioFileReader::open(write(dir, "damaged.m4a", damaged));
	CHECK(reader->info().frames == 11025);
	CHECK(readAll(*reader).frames() == 11025);

	// A co64 entry near 2^64 makes offset + size wrap around in a naive check.
	std::vector<char> co64 = m4a;
	const std::vector<size_t> stcoPath = boxPath(co64, {"moov", "trak", "mdia", "minf", "stbl", "stco"});
	REQUIRE(!stcoPath.empty());
	const size_t stco = stcoPath.back();
	REQUIRE(readBigEndian(co64, stco) == 20);
	const std::vector<char> co64Box = {'\0', '\0', '\0', '\x18', 'c', 'o', '6', '4', '\0', '\0', '\0', '\0', '\0', '\0',
		'\0', '\x01', '\xff', '\xff', '\xff', '\xff', '\xff', '\xff', '\xff', '\x00'};
	co64.erase(co64.begin() + static_cast<std::ptrdiff_t>(stco), co64.begin() + static_cast<std::ptrdiff_t>(stco + 20));
	co64.insert(co64.begin() + static_cast<std::ptrdiff_t>(stco), co64Box.begin(), co64Box.end());
	for (size_t i = 0; i + 1 < stcoPath.size(); ++i)
		writeBigEndian(co64, stcoPath[i], readBigEndian(co64, stcoPath[i]) + 4);
	CHECK_THROWS_WITH(
		AudioFileReader::open(write(dir, "co64.m4a", co64)), ContainsSubstring("cut off in its audio data"));

	// A constant sample size with more blocks than the file can hold must not reserve their table.
	std::vector<char> many = m4a;
	const std::vector<size_t> stszPath = boxPath(many, {"moov", "trak", "mdia", "minf", "stbl", "stsz"});
	REQUIRE(!stszPath.empty());
	writeBigEndian(many, stszPath.back() + 12, 1);
	writeBigEndian(many, stszPath.back() + 16, 0xfffff0);
	CHECK_THROWS_WITH(
		AudioFileReader::open(write(dir, "many.m4a", many)), ContainsSubstring("cut off in its audio data"));
}

TEST_CASE("a stream tells of AAC blocks that can't be read, not of damaged ones (#3195)", "[integration]")
{
	const bool warped = GENERATE(false, true);
	const bool cut = GENERATE(false, true);
	CAPTURE(warped, cut);
	const test::TempDir dir;
	const std::string path = repeated(dir, "aac-stereo-44100.aac", 20);
	const auto middle = std::filesystem::file_size(std::filesystem::u8path(path)) / 2;
	std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
	const int64_t frames = reader->info().frames;
	// Both while the reader has the file open, as when a network drive drops out: its blocks are known already.
	if (cut)
	{
		std::filesystem::resize_file(std::filesystem::u8path(path), middle);
	}
	else
	{
		std::fstream file(std::filesystem::u8path(path), std::ios::binary | std::ios::in | std::ios::out);
		file.seekp(static_cast<std::streamoff>(middle));
		file << std::string(1000, '\xff');
		file.close();
		REQUIRE(file.good());
	}
	if (warped)
	{
		const auto end = static_cast<double>(frames);
		reader = std::make_unique<dsp::WarpReader>(
			std::move(reader), std::vector<dsp::WarpPoint>{{0.0, 0.0}, {end, end}}, dsp::StretchAlgorithm{});
	}

	DiskStreamer streamer;
	const auto stream = streamer.open(std::move(reader), 44100.0);
	std::vector<float> output(size_t{512} * 2);
	const auto playNext = [&](int64_t count)
	{
		for (int64_t done = 0; done < count; done += 512)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (!stream->full() && std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			REQUIRE(stream->full());
			stream->read(output.data(), 512);
		}
	};
	playNext(frames / 4);
	CHECK(!stream->takeLost());
	playNext(frames - (frames / 4));
	CHECK(stream->takeLost() == cut);
	CHECK(!stream->failed());

	stream->seek(0); // before the cut, it can be read again
	playNext(frames / 4);
	CHECK(!stream->takeLost());
}

TEST_CASE("an unreadable optional tag doesn't refuse the file", "[integration]")
{
	const test::TempDir dir;

	// A damaged ilst item falls back to the edit list.
	std::vector<char> damaged = bytesOf(dataFile("aac-stereo-44100.m4a"));
	const std::vector<size_t> ilstPath = boxPath(damaged, {"moov", "udta", "meta", "ilst"});
	REQUIRE(!ilstPath.empty());
	writeBigEndian(damaged, ilstPath.back() + 8, 0x7ffffff0);
	CHECK(AudioFileReader::open(write(dir, "damaged-tag.m4a", damaged))->info().frames == 11025);

	// QuickTime's meta box has no version and flags, and its iTunSMPB tag still sets the length.
	std::vector<char> quickTime = bytesOf(dataFile("aac-stereo-44100-itunsmpb.m4a"));
	const std::vector<size_t> metaPath = boxPath(quickTime, {"moov", "udta", "meta"});
	REQUIRE(!metaPath.empty());
	REQUIRE(readBigEndian(quickTime, metaPath.back() + 8) == 0);
	quickTime.erase(quickTime.begin() + static_cast<std::ptrdiff_t>(metaPath.back() + 8),
		quickTime.begin() + static_cast<std::ptrdiff_t>(metaPath.back() + 12));
	for (const size_t box : metaPath)
		writeBigEndian(quickTime, box, readBigEndian(quickTime, box) - 4);
	CHECK(AudioFileReader::open(write(dir, "quicktime-meta.m4a", quickTime))->info().frames == 10000);
}

TEST_CASE("an iTunSMPB tag whose length is out of range is clamped to the stream", "[integration]")
{
	const test::TempDir dir;
	std::vector<char> bytes = bytesOf(dataFile("aac-stereo-44100-itunsmpb.m4a"));
	const std::string length = "0000000000002710";
	const std::string huge = "7fffffffffffffff";
	const auto at = std::search(bytes.begin(), bytes.end(), length.begin(), length.end());
	REQUIRE(at != bytes.end());
	std::copy(huge.begin(), huge.end(), at);
	CHECK(AudioFileReader::open(write(dir, "huge-tag.m4a", bytes))->info().frames == 11025);
}

TEST_CASE("a raw AAC file ending in an APEv2 and an ID3v1 tag decodes", "[integration]")
{
	const test::TempDir dir;
	const std::vector<char> adts = bytesOf(dataFile("aac-stereo-44100.aac"));
	const std::string item("\x04\x00\x00\x00\x00\x00\x00\x00Title\0test", 18);
	const auto size = static_cast<uint32_t>(item.size() + 32);
	const auto tagBytes = [](uint32_t tagSize, uint32_t flags)
	{
		std::vector<char> bytes(32, '\0');
		std::memcpy(bytes.data(), "APETAGEX", 8);
		bytes[8] = '\xd0'; // version 2000
		bytes[9] = '\x07';
		bytes[12] = static_cast<char>(tagSize & 0xffU);
		bytes[13] = static_cast<char>((tagSize >> 8U) & 0xffU);
		bytes[14] = static_cast<char>((tagSize >> 16U) & 0xffU);
		bytes[15] = static_cast<char>((tagSize >> 24U) & 0xffU);
		bytes[16] = '\x01'; // one item
		bytes[20] = static_cast<char>(flags & 0xffU);
		bytes[21] = static_cast<char>((flags >> 8U) & 0xffU);
		bytes[22] = static_cast<char>((flags >> 16U) & 0xffU);
		bytes[23] = static_cast<char>((flags >> 24U) & 0xffU);
		return bytes;
	};

	std::vector<char> tagged = adts;
	const auto append = [&tagged](const std::vector<char>& bytes)
	{ tagged.insert(tagged.end(), bytes.begin(), bytes.end()); };
	append(tagBytes(size, 0xa0000000U)); // a header is present, and this is one
	append(std::vector<char>(item.begin(), item.end()));
	append(tagBytes(size, 0x80000000U)); // a header is present
	append(std::vector<char>(128, '\0'));
	std::memcpy(tagged.data() + (tagged.size() - 128), "TAG", 3);
	const auto reader = AudioFileReader::open(write(dir, "tagged.aac", tagged));
	CHECK(reader->info().frames == 11264);
	CHECK(readAll(*reader).frames() == 11264);

	// A footer alone, without a header or an ID3v1 tag.
	std::vector<char> footerOnly = adts;
	footerOnly.insert(footerOnly.end(), item.begin(), item.end());
	const std::vector<char> footer = tagBytes(size, 0);
	footerOnly.insert(footerOnly.end(), footer.begin(), footer.end());
	CHECK(AudioFileReader::open(write(dir, "footer.aac", footerOnly))->info().frames == 11264);
}
