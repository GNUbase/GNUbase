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
// frames of delay and 10000 frames of audio.
#include "engine/audiofile/audiofile.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <string_view>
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

	// Gapless: the M4A files decode to the quarter second they were made from, whatever their encoder added. The ADTS
	// stream has no such information and decodes to its 12 blocks of 1024 frames less the first, which no decoder
	// gives complete.
	constexpr std::array<Fixture, 4> g_fixtures{{
		{"aac-mono-44100.m4a", "aac-mono-44100.wav", 1, 44100.0, 11025},
		{"aac-stereo-44100.m4a", "aac-stereo-44100.wav", 2, 44100.0, 11025},
		{"aac-stereo-48000.m4a", "aac-stereo-48000.wav", 2, 48000.0, 12000},
		{"aac-stereo-44100.aac", "aac-stereo-44100-adts.wav", 2, 44100.0, 11264},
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
				CHECK(std::abs(buffer[i] - whole.samples[(static_cast<size_t>(frame) * channels) + i]) < 1e-4f);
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
	const uint32_t size = static_cast<uint32_t>(item.size() + 32);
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
