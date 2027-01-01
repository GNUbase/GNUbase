// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/channelorder.h"
#include "engine/audiofile/file.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <dr_flac.h>
#include <dr_mp3.h>
#include <dr_wav.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

using namespace gnubase::engine;
namespace test = gnubase::test;
using Catch::Matchers::ContainsSubstring;

namespace
{
	constexpr double g_pi = 3.14159265358979323846;

	std::string utf8(const std::filesystem::path& path)
	{
		return path.u8string();
	}

	std::string dataFile(const char* name)
	{
		return utf8(std::filesystem::path(GNUBASE_TEST_DATA_DIR) / name);
	}

	// Sines at a different pitch per channel, starting with full scale and silence to test the extremes.
	test::Audio testSignal(int channels, int sampleRate, size_t frames)
	{
		test::Audio audio;
		audio.channels = channels;
		audio.sampleRate = sampleRate;
		audio.samples.resize(frames * static_cast<size_t>(channels));
		for (size_t frame = 0; frame < frames; ++frame)
			for (int channel = 0; channel < channels; ++channel)
			{
				const double pitch = 220.0 * (channel + 1);
				auto value =
					static_cast<float>(0.8 * std::sin(2.0 * g_pi * pitch * static_cast<double>(frame) / sampleRate));
				if (frame < 3)
					value = std::vector<float>{1.0f, -1.0f, 0.0f}[frame];
				audio.samples[(frame * static_cast<size_t>(channels)) + static_cast<size_t>(channel)] = value;
			}
		return audio;
	}

	// Writes audio in three pieces, to test that writes add up.
	void writeFile(const std::string& path, const test::Audio& audio, WriteOptions options)
	{
		options.sampleRate = audio.sampleRate;
		options.channels = audio.channels;
		const auto writer = AudioFileWriter::create(path, options);
		const size_t frames = audio.frames();
		const size_t first = frames / 3;
		const auto channels = static_cast<size_t>(audio.channels);
		writer->write(audio.samples.data(), first);
		writer->write(audio.samples.data() + (first * channels), first);
		writer->write(audio.samples.data() + (2 * first * channels), frames - (2 * first));
		writer->close();
	}

	test::Audio readAll(AudioFileReader& reader)
	{
		test::Audio audio;
		audio.channels = reader.info().channels;
		audio.sampleRate = static_cast<int>(reader.info().sampleRate);
		std::vector<float> buffer(1000 * static_cast<size_t>(audio.channels));
		while (const size_t frames = reader.read(buffer.data(), 1000))
			audio.samples.insert(audio.samples.end(), buffer.begin(),
				buffer.begin() + static_cast<std::ptrdiff_t>(frames * static_cast<size_t>(audio.channels)));
		return audio;
	}

	test::Audio readAll(const std::string& path)
	{
		const auto reader = AudioFileReader::open(path);
		return readAll(*reader);
	}

	std::string head(const std::string& path, size_t bytes)
	{
		std::ifstream file(std::filesystem::u8path(path), std::ios::binary);
		std::string text(bytes, '\0');
		file.read(text.data(), static_cast<std::streamsize>(bytes));
		return text;
	}

	void writeBytes(const std::string& path, const std::string& bytes)
	{
		std::ofstream(std::filesystem::u8path(path), std::ios::binary) << bytes;
	}

	std::string allBytes(const std::string& path)
	{
		return head(path, static_cast<size_t>(std::filesystem::file_size(std::filesystem::u8path(path))));
	}

	// Where the pages of an Ogg file start, and its size at the end. A page's header has 27 bytes, the last one the
	// number of the sizes that follow it, which add up to the page's data.
	std::vector<size_t> oggPages(const std::string& bytes)
	{
		std::vector<size_t> starts{0};
		while (starts.back() < bytes.size())
		{
			const size_t start = starts.back();
			REQUIRE(bytes.compare(start, 4, "OggS") == 0);
			const auto sizes = static_cast<size_t>(static_cast<unsigned char>(bytes.at(start + 26)));
			size_t end = start + 27 + sizes;
			for (size_t i = 0; i < sizes; ++i)
				end += static_cast<unsigned char>(bytes.at(start + 27 + i));
			starts.push_back(end);
		}
		return starts;
	}

	// Gives the Ogg page from start to end another granule position, the frame its audio ends at, and the checksum
	// for it.
	void setGranule(std::string& bytes, size_t start, size_t end, uint32_t granule)
	{
		const auto put = [&bytes](size_t at, uint32_t value)
		{
			for (size_t i = 0; i < 4; ++i)
				bytes.at(at + i) = static_cast<char>((value >> (8U * i)) & 0xffU);
		};
		put(start + 6, granule);
		put(start + 10, 0);
		put(start + 22, 0);
		uint32_t checksum = 0;
		for (size_t i = start; i < end; ++i)
		{
			checksum ^= static_cast<uint32_t>(static_cast<unsigned char>(bytes.at(i))) << 24U;
			for (int bit = 0; bit < 8; ++bit)
				checksum = (checksum << 1U) ^ ((checksum >> 31U) != 0 ? 0x04c11db7U : 0U);
		}
		put(start + 22, checksum);
	}

	// The level of the difference between actual and expected relative to expected's, for lossy formats.
	double relativeError(const std::vector<float>& actual, const std::vector<float>& expected)
	{
		REQUIRE(actual.size() == expected.size());
		double error = 0.0;
		double level = 0.0;
		for (size_t i = 0; i < expected.size(); ++i)
		{
			error += std::pow(static_cast<double>(actual[i]) - expected[i], 2.0);
			level += std::pow(static_cast<double>(expected[i]), 2.0);
		}
		return std::sqrt(error / level);
	}

	struct Case
	{
		AudioFormat format;
		SampleFormat sampleFormat;
		int channels;
		int sampleRate;
		float tolerance; // one step of the format, plus float rounding
	};

	// File callbacks for the decoders like the readers' (src/engine/audiofile/reader.cpp). The read callback has the
	// same code as the decoders' own for files they open themselves.
	size_t readCallback(void* file, void* buffer, size_t bytes)
	{
		return std::fread(buffer, 1, bytes, static_cast<std::FILE*>(file));
	}

	template <typename Origin> uint32_t seekCallback(void* file, int offset, Origin origin)
	{
		const std::array<int, 3> whence{SEEK_SET, SEEK_CUR, SEEK_END}; // the decoders' origins in their order
		return detail::seekFile(static_cast<std::FILE*>(file), offset, whence.at(static_cast<size_t>(origin))) ? 1 : 0;
	}

	template <typename Position> uint32_t tellCallback(void* file, Position* position)
	{
		*position = detail::tellFile(static_cast<std::FILE*>(file));
		return *position >= 0 ? 1 : 0;
	}
}

TEST_CASE("every writable format reads back through an independent decoder", "[integration]")
{
	const Case cases[] = {
		{AudioFormat::Wav, SampleFormat::Int16, 2, 48000, 1.0f / 32768.0f},
		{AudioFormat::Wav, SampleFormat::Int24, 3, 96000, 1.0f / 8388608.0f},
		{AudioFormat::Wav, SampleFormat::Int32, 1, 44100, 1e-6f},
		{AudioFormat::Wav, SampleFormat::Float32, 6, 48000, 0.0f},
		{AudioFormat::Wav, SampleFormat::Float64, 2, 48000, 0.0f},
		{AudioFormat::Wav, SampleFormat::Float64, 3, 44100, 0.0f}, // WAVE_FORMAT_EXTENSIBLE
		{AudioFormat::Aiff, SampleFormat::Int16, 2, 44100, 1.0f / 32768.0f},
		{AudioFormat::Aiff, SampleFormat::Int24, 1, 96000, 1.0f / 8388608.0f},
		{AudioFormat::Aiff, SampleFormat::Int32, 2, 88200, 1e-6f},
		{AudioFormat::Flac, SampleFormat::Int16, 2, 44100, 1.0f / 32768.0f},
		{AudioFormat::Flac, SampleFormat::Int24, 2, 192000, 1.0f / 8388608.0f},
	};
	const test::TempDir dir;
	int index = 0;
	for (const Case& c : cases)
	{
		INFO("case " << index);
		const std::string path = utf8(dir.path() / ("case" + std::to_string(index++)));
		// An odd number of frames, so some cases need a pad byte after their data.
		const test::Audio audio = testSignal(c.channels, c.sampleRate, 5001);
		WriteOptions options;
		options.format = c.format;
		options.sampleFormat = c.sampleFormat;
		writeFile(path, audio, options);

		const auto reader = AudioFileReader::open(path);
		const AudioFileInfo& info = reader->info();
		CHECK(info.format == c.format);
		CHECK(info.sampleFormat == c.sampleFormat);
		CHECK(info.sampleRate == c.sampleRate);
		CHECK(info.channels == c.channels);
		CHECK(info.frames == 5001);
		const test::AudioDiff diff = test::compareAudio(readAll(*reader), audio, c.tolerance * 1.01f);
		INFO(diff.report);
		CHECK(diff.equal);
	}
}

TEST_CASE("MP3 and Ogg Vorbis files read back as the signal, with its exact length (#2412)", "[integration]")
{
	struct Lossy
	{
		AudioFormat format;
		int channels;
		int sampleRate;
		int mp3BitRate;
		bool mp3HighQuality;
	};
	const test::TempDir dir;
	int index = 0;
	for (const Lossy& c : {Lossy{AudioFormat::Mp3, 2, 44100, 192, false}, {AudioFormat::Mp3, 2, 48000, 128, true},
			 {AudioFormat::Mp3, 1, 32000, 64, false}, {AudioFormat::Mp3, 2, 22050, 128, false},
			 {AudioFormat::OggVorbis, 2, 44100, 0, false}, {AudioFormat::OggVorbis, 1, 96000, 0, false},
			 {AudioFormat::OggVorbis, 6, 48000, 0, false}})
	{
		INFO("case " << index);
		const std::string path = utf8(dir.path() / ("lossy" + std::to_string(index++)));
		test::Audio audio = testSignal(c.channels, c.sampleRate, 20001);
		std::fill_n(audio.samples.begin(), 3 * c.channels, 0.0F); // the full-scale click
		if (c.channels == 6) // the LFE channel, which Vorbis cuts above some 100 Hz: a low signal
			for (size_t frame = 0; frame < audio.frames(); ++frame)
				audio.samples[(frame * 6) + 5] =
					static_cast<float>(0.5 * std::sin(2.0 * g_pi * 40.0 * static_cast<double>(frame) / c.sampleRate));
		WriteOptions options;
		options.format = c.format;
		options.mp3BitRate = c.mp3BitRate;
		options.mp3HighQuality = c.mp3HighQuality;
		options.oggQuality = 5;
		writeFile(path, audio, options);

		const auto reader = AudioFileReader::open(path);
		CHECK(reader->info().format == c.format);
		CHECK(reader->info().sampleRate == c.sampleRate);
		CHECK(reader->info().channels == c.channels);
		CHECK(reader->info().frames == 20001);
		if (c.channels == 6) // written in Vorbis's order, L C R Ls Rs LFE, and read in WAVE's (#3117)
		{
			const std::array<size_t, 6> written{0, 2, 1, 5, 3, 4};
			test::Audio expected = audio;
			for (size_t frame = 0; frame < audio.frames(); ++frame)
				for (size_t channel = 0; channel < 6; ++channel)
					expected.samples[(frame * 6) + channel] = audio.samples[(frame * 6) + written.at(channel)];
			audio = std::move(expected);
		}
		CHECK(relativeError(readAll(*reader).samples, audio.samples) < 0.05);
	}
}

TEST_CASE("surround Ogg Vorbis files are read in WAVE's speaker order (#3117)", "[integration]")
{
	// Each channel of the file as it is written has a level of its own. sources: the written channel of each one read.
	struct Layout
	{
		std::vector<int> channelOrder; // WriteOptions'
		std::vector<int> sources;
		std::vector<uint32_t> speakers; // read; empty if unknown
	};
	const std::vector<Layout> layouts{
		{{}, {0, 2, 1}, {1, 2, 4}},
		{{}, {0, 1, 2, 3}, {1, 2, 0x10, 0x20}},
		{{}, {0, 2, 1, 3, 4}, {1, 2, 4, 0x10, 0x20}},
		{{}, {0, 2, 1, 5, 3, 4}, {1, 2, 4, 8, 0x10, 0x20}},
		{{}, {0, 2, 1, 6, 5, 3, 4}, {1, 2, 4, 8, 0x100, 0x200, 0x400}},
		{{}, {0, 2, 1, 7, 5, 6, 3, 4}, {1, 2, 4, 8, 0x10, 0x20, 0x200, 0x400}},
		// The order is what Vorbis's own layout gives: nothing to say.
		{{0, 2, 1, 4, 5, 3}, {0, 2, 1, 5, 3, 4}, {1, 2, 4, 8, 0x10, 0x20}},
		// 5.0.2, LRS and LRC+LFE, which Vorbis doesn't have.
		{{0, 2, 1, 3, 4, 5, 6}, {0, 2, 1, 3, 4, 5, 6}, {}},
		{{0, 1, 2}, {0, 1, 2}, {}},
		{{0, 2, 1, 3}, {0, 2, 1, 3}, {}},
	};
	const test::TempDir dir;
	for (size_t i = 0; i < layouts.size(); ++i)
	{
		CAPTURE(i);
		const Layout& layout = layouts[i];
		const auto channels = layout.sources.size();
		test::Audio audio;
		audio.channels = static_cast<int>(channels);
		audio.sampleRate = 48000;
		for (size_t frame = 0; frame < 24000; ++frame)
			for (size_t c = 0; c < channels; ++c)
				audio.samples.push_back(static_cast<float>(0.1 * static_cast<double>(c + 1) *
					std::sin(2.0 * g_pi * 40.0 * static_cast<double>(frame) / 48000.0)));
		WriteOptions options;
		options.format = AudioFormat::OggVorbis;
		options.oggQuality = 8;
		options.channelOrder = layout.channelOrder;
		const std::string path = utf8(dir.path() / ("surround" + std::to_string(i) + ".ogg"));
		writeFile(path, audio, options);

		const auto reader = AudioFileReader::open(path);
		const test::Audio read = readAll(*reader);
		REQUIRE(read.frames() == 24000);
		for (size_t c = 0; c < channels; ++c)
		{
			CAPTURE(c);
			double sum = 0.0;
			for (size_t frame = 1200; frame < 22800; ++frame) // 18 periods
				sum += std::pow(static_cast<double>(read.samples[(frame * channels) + c]), 2.0);
			const double amplitude = std::sqrt(sum / 10800.0);
			const auto source = static_cast<size_t>(layout.sources[c]);
			CHECK(amplitude > (0.1 * static_cast<double>(source + 1)) - 0.05);
			if (source + 1 < channels) // the last one written is the loudest; libvorbis raises it if it is 5.1's LFE
				CHECK(amplitude < (0.1 * static_cast<double>(source + 1)) + 0.05);
		}

		const auto& speakers = reader->info().channelSpeakers;
		CHECK(speakers.has_value() == !layout.speakers.empty());
		if (speakers)
			CHECK(std::equal(layout.speakers.begin(), layout.speakers.end(), speakers->begin()));

		// A seek and reads of a few frames give the same samples.
		reader->seek(12345);
		std::vector<float> part(100 * channels);
		REQUIRE(reader->read(part.data(), 7) == 7);
		REQUIRE(reader->read(part.data() + (7 * channels), 93) == 93);
		CHECK(relativeError(part,
				  {read.samples.begin() + static_cast<std::ptrdiff_t>(12345 * channels),
					  read.samples.begin() + static_cast<std::ptrdiff_t>(12445 * channels)}) < 1e-6);

		CHECK((head(path, 4096).find("GNUBASE_CHANNEL_ORDER") != std::string::npos) == layout.speakers.empty());
	}
}

TEST_CASE(
	"an Ogg Vorbis file with a channel order that isn't one of its channels has Vorbis's (#3117)", "[integration]")
{
	const test::TempDir dir;
	const std::string path = utf8(dir.path() / "comment.ogg");
	test::Audio audio;
	audio.channels = 3;
	audio.sampleRate = 48000;
	for (size_t frame = 0; frame < 9600; ++frame)
		for (size_t c = 0; c < 3; ++c)
			audio.samples.push_back(static_cast<float>(0.2 * static_cast<double>(c + 1) *
				std::sin(2.0 * g_pi * 200.0 * static_cast<double>(frame) / 48000.0)));
	for (const char* order : {"0 1 1", "0 1 7", "0,1,2", "0 1", "0 1 2 3 4 5", ""})
	{
		CAPTURE(order);
		// The writer refuses such an order: the title's comment becomes the order's, which is as long.
		const std::string comment = std::string("GNUBASE_CHANNEL_ORDER=") + order;
		WriteOptions options;
		options.format = AudioFormat::OggVorbis;
		options.oggQuality = 8;
		options.tags.emplace();
		options.tags->title = std::string(comment.size() - 6, 'x');
		writeFile(path, audio, options);
		std::string bytes = allBytes(path);
		const size_t at = bytes.find("TITLE=x");
		REQUIRE(at != std::string::npos);
		bytes.replace(at, comment.size(), comment);
		const std::vector<size_t> pages = oggPages(bytes);
		REQUIRE(at > pages.at(1));
		REQUIRE(at + comment.size() < pages.at(2));
		setGranule(bytes, pages.at(1), pages.at(2), 0); // for the checksum
		writeBytes(path, bytes);

		const auto reader = AudioFileReader::open(path);
		CHECK(reader->info().channelSpeakers == std::array<uint32_t, 8>{1, 2, 4});
		const test::Audio read = readAll(*reader);
		REQUIRE(read.frames() == 9600);
		for (const auto& [channel, source] : {std::pair<size_t, size_t>{0, 0}, {1, 2}, {2, 1}})
		{
			double sum = 0.0;
			for (size_t frame = 1200; frame < 8400; ++frame) // 30 periods
				sum += std::pow(static_cast<double>(read.samples[(frame * 3) + channel]), 2.0);
			CHECK(std::abs(std::sqrt(sum / 3600.0) - (0.2 * static_cast<double>(source + 1))) < 0.05);
		}
	}
}

TEST_CASE("channels whose speakers aren't all known and different keep their order (#3117)", "[unit]")
{
	using Order = detail::ChannelOrder;
	CHECK(detail::waveOrder({4, 1, 2, 0x10, 0x20, 8}, 6) == Order{1, 2, 0, 5, 3, 4});
	CHECK(detail::waveOrder({4, 1, 2, 0x100}, 4) == Order{1, 2, 0, 3});
	CHECK(detail::waveOrder({4, 1, 2, 0}, 4) == Order{0, 1, 2, 3});
	CHECK(detail::waveOrder({4, 1, 2, 1, 2}, 5) == Order{0, 1, 2, 3, 4});
	CHECK(detail::waveOrder({4, 1, 2, 8, 0x10, 0x20, 0x200, 0x400}, 9) == Order{0, 1, 2, 3, 4, 5, 6, 7, 8});
	CHECK(!detail::vorbisSpeakers(0));
	CHECK(!detail::vorbisSpeakers(9));

	CHECK(detail::parseChannelOrder(detail::channelOrderText({2, 0, 1}), 3) == Order{2, 0, 1});
	for (const char* text : {"", "0 1", "0 1 2 3", "0 1 1", "0 1 3", "0 1 -2", "0  1 2", " 0 1 2", "0 1 2 ", "0,1,2",
			 "0 1 99999999999999999999999"})
	{
		CAPTURE(text);
		CHECK(!detail::parseChannelOrder(text, 3));
	}
}

TEST_CASE("MP3 files of the lowest bit rates start late, as they have no room for the delay (#2412)", "[integration]")
{
	const test::TempDir dir;
	const std::string path = utf8(dir.path() / "low.mp3");
	test::Audio audio = testSignal(2, 48000, 20001);
	std::fill_n(audio.samples.begin(), 6, 0.0F); // the full-scale click
	WriteOptions options;
	options.format = AudioFormat::Mp3;
	for (const auto& [bitRate, delay] : {std::pair<int, size_t>{56, 1105}, {64, 0}})
	{
		INFO(bitRate);
		options.mp3BitRate = bitRate;
		writeFile(path, audio, options);
		const test::Audio read = readAll(path);
		if (delay == 0)
			CHECK(read.frames() == 20001);
		REQUIRE(read.frames() >= 20001 + delay);
		const auto start = read.samples.begin() + static_cast<std::ptrdiff_t>(delay * 2);
		CHECK(relativeError({start, start + 40002}, audio.samples) < 0.05);
	}
}

TEST_CASE(
	"chained Ogg Vorbis streams are read up to one with other channels, damaged ones too (#2412)", "[integration]")
{
	const test::TempDir dir;
	const std::string path = utf8(dir.path() / "chained.ogg");
	WriteOptions options;
	options.format = AudioFormat::OggVorbis;
	const std::string stereo = allBytes(dataFile("sine440.ogg")); // at 44.1 kHz, with another serial number
	const int64_t stereoFrames = AudioFileReader::open(dataFile("sine440.ogg"))->info().frames;

	writeFile(path, testSignal(2, 44100, 20001), options);
	writeBytes(path, allBytes(path) + stereo);
	CHECK(AudioFileReader::open(path)->info().frames == 20001 + stereoFrames);
	const test::Audio both = readAll(path);
	REQUIRE(static_cast<int64_t>(both.frames()) == 20001 + stereoFrames);
	const std::vector<float> second(both.samples.begin() + 40002, both.samples.end());
	CHECK(relativeError(second, readAll(dataFile("sine440.ogg")).samples) < 0.01);

	writeFile(path, testSignal(6, 44100, 60000), options);
	const std::string surround = allBytes(path);
	writeBytes(path, surround + stereo);
	CHECK(AudioFileReader::open(path)->info().frames == 60000);
	CHECK(readAll(path).frames() == 60000);

	// Without the second-to-last page, the position stays behind, so it doesn't tell where the stream ends.
	std::vector<size_t> pages = oggPages(surround);
	REQUIRE(pages.size() > 6);
	const size_t last = pages.at(pages.size() - 2);
	writeBytes(path, surround.substr(0, pages.at(pages.size() - 3)) + surround.substr(last) + stereo);
	const auto damaged = AudioFileReader::open(path);
	CHECK(damaged->info().frames == 60000);
	const test::Audio rest = readAll(*damaged);
	CHECK(rest.frames() > 30000);
	CHECK(rest.frames() < 60000);
	CHECK(damaged->read(std::vector<float>(6000).data(), 1000) == 0);

	// Pages from the middle on that put the position past the end, which the last page has at 50000.
	std::string wrong = surround;
	for (size_t page = pages.size() / 2; pages.at(page) < last; ++page)
		setGranule(wrong, pages.at(page), pages.at(page + 1), 90000);
	setGranule(wrong, last, wrong.size(), 50000);
	writeBytes(path, wrong);
	CHECK(AudioFileReader::open(path)->info().frames == 50000);
	CHECK(readAll(path).frames() <= 50000);
}

TEST_CASE("MP3 bit rate, Ogg Vorbis quality and tags reach the file (#2412)", "[integration]")
{
	const test::TempDir dir;
	const test::Audio audio = testSignal(2, 48000, 96000); // two seconds
	int index = 0;
	const auto written = [&](const WriteOptions& options)
	{
		const std::string path = utf8(dir.path() / ("options" + std::to_string(index++)));
		writeFile(path, audio, options);
		return head(path, std::filesystem::file_size(std::filesystem::u8path(path)));
	};
	WriteOptions options;
	options.format = AudioFormat::Mp3;
	for (const int bitRate : {32, 128, 320})
	{
		INFO(bitRate);
		options.mp3BitRate = bitRate;
		const double size = bitRate * 1000.0 / 8.0 * 2.0;
		// The frame with the length and the encoder's delay add at most four frames of 24 ms.
		CHECK(static_cast<double>(written(options).size()) >= size);
		CHECK(static_cast<double>(written(options).size()) <= size * 1.05);
	}

	options.tags = FileTags{"F\xc3\xbcr Elise", "Ludwig", "", "1810", "Classical", "3/12", "Bagatelle"};
	std::string file = written(options);
	// ID3v2.4: the version, then frames with their size, two bytes of flags and 3 for UTF-8.
	CHECK(file.substr(0, 6) == std::string("ID3\4\0\0", 6));
	const auto id3 = [&file](const std::string& frame) { return file.find(frame) != std::string::npos; };
	CHECK(id3(std::string("TIT2\0\0\0\x0b\0\0\3F\xc3\xbcr Elise", 21)));
	CHECK(id3(std::string("TPE1\0\0\0\7\0\0\3Ludwig", 17)));
	CHECK(id3(std::string("TDRC\0\0\0\5\0\0\3", 11) + "1810"));
	CHECK(id3("Classical"));
	CHECK(id3(std::string("TRCK\0\0\0\5\0\0\3", 11) + "3/12"));
	CHECK(id3(std::string("COMM\0\0\0\x0e\0\0\3und\0", 15) + "Bagatelle"));
	CHECK(!id3("TALB"));
	const std::string tagged = utf8(dir.path() / "tagged.mp3");
	writeFile(tagged, audio, options);
	CHECK(AudioFileReader::open(tagged)->info().frames == 96000);

	options.format = AudioFormat::OggVorbis;
	file = written(options);
	for (const char* comment : {"TITLE=F\xc3\xbcr Elise", "ARTIST=Ludwig", "DATE=1810", "GENRE=Classical",
			 "TRACKNUMBER=3/12", "COMMENT=Bagatelle"})
	{
		INFO(comment);
		CHECK_THAT(file, ContainsSubstring(comment));
	}
	CHECK(file.find("ALBUM") == std::string::npos);
	CHECK(file == written(options)); // the same audio gives the same file
	options.oggQuality = -1;
	const size_t small = written(options).size();
	options.oggQuality = 10;
	CHECK(small < file.size());
	CHECK(file.size() < written(options).size());
}

TEST_CASE("WAV files written by other programs read back exactly", "[integration]")
{
	const test::TempDir dir;
	const test::Audio audio = testSignal(2, 48000, 3000);
	const std::string path = utf8(dir.path() / "other.wav");
	test::writeWav(path, audio);
	CHECK(test::compareAudio(readAll(path), audio, 0.0f).equal);
}

TEST_CASE("BWF files keep their description chunk", "[integration]")
{
	const test::TempDir dir;
	const std::string path = utf8(dir.path() / "take.wav");
	BroadcastInfo broadcast;
	broadcast.description = "Take 3, vocals";
	broadcast.originator = "GNUbase";
	broadcast.originatorReference = "GNU-0001";
	broadcast.originationDate = "2026-10-27";
	broadcast.originationTime = "21:05:00";
	broadcast.timeReference = 3600ULL * 48000;
	WriteOptions options;
	options.broadcast = broadcast;
	writeFile(path, testSignal(2, 48000, 1000), options);

	const auto reader = AudioFileReader::open(path);
	REQUIRE(reader->info().broadcast.has_value());
	const BroadcastInfo read = reader->info().broadcast.value_or(BroadcastInfo{});
	CHECK(read.description == broadcast.description);
	CHECK(read.originator == broadcast.originator);
	CHECK(read.originatorReference == broadcast.originatorReference);
	CHECK(read.originationDate == broadcast.originationDate);
	CHECK(read.originationTime == broadcast.originationTime);
	CHECK(read.timeReference == broadcast.timeReference);
	CHECK(reader->info().frames == 1000);
}

TEST_CASE("WAV files become RF64 when asked, and reserve room for it otherwise", "[integration]")
{
	const test::TempDir dir;
	const test::Audio audio = testSignal(2, 48000, 2000);
	WriteOptions options;
	options.sampleFormat = SampleFormat::Float32;

	const std::string always = utf8(dir.path() / "always.wav");
	options.rf64 = Rf64::Always;
	writeFile(always, audio, options);
	CHECK(head(always, 4) == "RF64");
	CHECK(head(always, 16).substr(12, 4) == "ds64");
	CHECK(test::compareAudio(readAll(always), audio, 0.0f).equal);

	const std::string automatic = utf8(dir.path() / "auto.wav");
	options.rf64 = Rf64::Auto;
	writeFile(automatic, audio, options);
	CHECK(head(automatic, 4) == "RIFF"); // small files stay plain WAV
	CHECK(head(automatic, 16).substr(12, 4) == "JUNK");
	CHECK(test::compareAudio(readAll(automatic), audio, 0.0f).equal);
}

TEST_CASE("WAV without RF64 and AIFF refuse a write past 4 GB, with room for the pad byte (#2096)", "[integration]")
{
	// A limit of about 1000 bytes instead of 4 GB: mono 24-bit frames are 3 bytes, so the data size is odd every
	// other frame, and the pad byte that closing adds must still fit. Each limit is one at which the last frame that
	// fits without the pad byte leaves odd data that reaches the limit exactly: 80 + 921 bytes for WAV, 54 + 945 for
	// AIFF, so the pad byte would make the file one byte too large.
	const test::TempDir dir;
	WriteOptions options;
	options.channels = 1;
	options.rf64 = Rf64::Never;
	options.format = GENERATE(AudioFormat::Wav, AudioFormat::Aiff);
	const uint64_t size = options.format == AudioFormat::Wav ? 1001 : 999;
	struct Limit
	{
		explicit Limit(uint64_t bytes) { detail::setFileSizeLimit(bytes); }
		~Limit() { detail::setFileSizeLimit(0); }
		Limit(const Limit&) = delete;
		Limit& operator=(const Limit&) = delete;
		Limit(Limit&&) = delete;
		Limit& operator=(Limit&&) = delete;
	} const limit(size);
	const std::string path = utf8(dir.path() / "full");
	const float sample = 0.5f;
	size_t frames = 0;
	{
		const auto writer = AudioFileWriter::create(path, options);
		try
		{
			for (; frames < 1000; ++frames)
				writer->write(&sample, 1);
		}
		catch (const AudioFileFull&) // NOLINT(bugprone-empty-catch): the file is full, as expected
		{
		}
		REQUIRE(frames < 1000);
		writer->close();
	}
	CHECK(std::filesystem::file_size(std::filesystem::u8path(path)) <= size);
	CHECK(std::filesystem::file_size(std::filesystem::u8path(path)) > size - 6); // one more frame and its pad byte
	CHECK(AudioFileReader::open(path)->info().frames == static_cast<int64_t>(frames));
}

TEST_CASE("Ogg Vorbis and MP3 files decode to their signal", "[integration]")
{
	// Half a second of a 440 Hz sine at half scale on the left channel and silence on the right, at 44.1 kHz.
	for (const auto& [name, format] :
		{std::pair{"sine440.ogg", AudioFormat::OggVorbis}, {"sine440.mp3", AudioFormat::Mp3}})
	{
		INFO(name);
		const auto reader = AudioFileReader::open(dataFile(name));
		CHECK(reader->info().format == format);
		CHECK(reader->info().sampleRate == 44100.0);
		REQUIRE(reader->info().channels == 2);
		CHECK(std::abs(reader->info().frames - 22050) < 2400); // MP3 may add encoder padding
		const test::Audio audio = readAll(*reader);
		CHECK(static_cast<int64_t>(audio.frames()) == reader->info().frames);

		// The middle 0.3 seconds: level and pitch of the left channel, silence on the right.
		double sum = 0.0;
		double right = 0.0;
		int crossings = 0;
		const size_t start = 4410;
		const size_t end = start + 13230;
		for (size_t frame = start; frame < end; ++frame)
		{
			const float left = audio.samples[frame * 2];
			sum += static_cast<double>(left) * left;
			right = std::max(right, static_cast<double>(std::abs(audio.samples[(frame * 2) + 1])));
			if ((audio.samples[(frame - 1) * 2] < 0.0f) != (left < 0.0f))
				++crossings;
		}
		const double rms = std::sqrt(sum / static_cast<double>(end - start));
		CHECK(std::abs(rms - (0.5 / std::sqrt(2.0))) < 0.02);
		CHECK(right < 0.01);
		CHECK(std::abs((crossings / 2.0 / 0.3) - 440.0) < 5.0);
	}
}

TEST_CASE("reading continues where seek says, in every format", "[integration]")
{
	const test::TempDir dir;
	const test::Audio audio = testSignal(2, 48000, 6000);
	std::vector<std::string> paths{dataFile("sine440.ogg"), dataFile("sine440.mp3")};
	for (const AudioFormat format : {AudioFormat::Wav, AudioFormat::Aiff, AudioFormat::Flac})
	{
		WriteOptions options;
		options.format = format;
		options.sampleFormat = SampleFormat::Int24;
		paths.push_back(utf8(dir.path() / ("seek" + std::to_string(paths.size()))));
		writeFile(paths.back(), audio, options);
	}
	for (const std::string& path : paths)
	{
		INFO(path);
		const test::Audio whole = readAll(path);
		const auto reader = AudioFileReader::open(path);
		for (const size_t frame : {size_t{4321}, size_t{17}, size_t{0}})
		{
			reader->seek(static_cast<int64_t>(frame));
			std::vector<float> buffer(20);
			REQUIRE(reader->read(buffer.data(), 10) == 10);
			for (size_t i = 0; i < buffer.size(); ++i)
				CHECK(std::abs(buffer[i] - whole.samples[(frame * 2) + i]) < 1e-4f);
		}
		CHECK_THROWS_AS(reader->seek(reader->info().frames + 1), AudioFileError);
	}
}

TEST_CASE("a file that was written but never closed reads back the frames on the disk (#581)", "[integration]")
{
	const Case cases[] = {
		{AudioFormat::Wav, SampleFormat::Int16, 2, 48000, 1.0f / 32768.0f},
		{AudioFormat::Wav, SampleFormat::Float32, 2, 48000, 0.0f}, // with a fact chunk
		{AudioFormat::Aiff, SampleFormat::Int24, 2, 48000, 1.0f / 8388608.0f},
		{AudioFormat::Flac, SampleFormat::Int24, 2, 48000, 1.0f / 8388608.0f},
	};
	const test::TempDir dir;
	const test::Audio audio = testSignal(2, 48000, 48000);
	int index = 0;
	for (const Case& c : cases)
	{
		INFO("case " << index);
		const std::string path = utf8(dir.path() / ("open" + std::to_string(index)));
		const std::string crashed = utf8(dir.path() / ("crashed" + std::to_string(index++)));
		WriteOptions options;
		options.format = c.format;
		options.sampleFormat = c.sampleFormat;
		options.channels = c.channels;
		options.sampleRate = c.sampleRate;
		const auto writer = AudioFileWriter::create(path, options);
		writer->write(audio.samples.data(), audio.frames());
		{
			// What a crash leaves: the bytes on the disk so far, with the header as it was written at the start.
			std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
			REQUIRE(in);
			std::ofstream out(std::filesystem::u8path(crashed), std::ios::binary);
			out << in.rdbuf();
		}
		writer->close();

		const auto reader = AudioFileReader::open(crashed);
		const test::Audio read = readAll(*reader);
		CHECK(reader->info().frames == static_cast<int64_t>(read.frames()));
		CHECK(read.frames() > audio.frames() / 2); // all but what was still in the buffers
		REQUIRE(read.frames() <= audio.frames());
		test::Audio start = audio;
		start.samples.resize(read.samples.size());
		const test::AudioDiff diff = test::compareAudio(read, start, c.tolerance * 1.01f);
		INFO(diff.report);
		CHECK(diff.equal);
		reader->seek(static_cast<int64_t>(read.frames() / 2));
		std::vector<float> frame(2);
		CHECK(reader->read(frame.data(), 1) == 1);
	}
}

TEST_CASE("the format is recognized from the content, not the file name", "[integration]")
{
	const test::TempDir dir;
	const std::string path = utf8(dir.path() / "actually-flac.wav");
	WriteOptions options;
	options.format = AudioFormat::Flac;
	options.sampleFormat = SampleFormat::Int16;
	writeFile(path, testSignal(1, 44100, 100), options);
	CHECK(AudioFileReader::open(path)->info().format == AudioFormat::Flac);
}

TEST_CASE("a file being read can be deleted, and reads on", "[integration]")
{
	// As on the other platforms, so that a file the engine plays, such as a frozen track's freeze file, can be removed
	// meanwhile (#951). Much larger than stdio's first-read buffer, so the reads after the remove come from the file
	// itself and show that a deleted file reads on (#963).
	const test::TempDir dir;
	const std::string path = utf8(dir.path() / "open.wav");
	const test::Audio audio = testSignal(1, 48000, 48000);
	writeFile(path, audio, {});
	const auto reader = AudioFileReader::open(path);
	std::vector<float> buffer(48000);
	REQUIRE(reader->read(buffer.data(), 500) == 500);
	std::error_code error;
	CHECK(std::filesystem::remove(std::filesystem::u8path(path), error));
	CHECK_FALSE(error);
	CHECK_FALSE(std::filesystem::exists(std::filesystem::u8path(path)));
	CHECK(reader->read(buffer.data() + 500, 47500) == 47500);
	CHECK(std::abs(buffer[5000] - audio.samples[5000]) < 1e-4f);
	CHECK(std::abs(buffer[47999] - audio.samples[47999]) < 1e-4f);
}

TEST_CASE("replaceFile moves one file over another", "[integration]")
{
	const test::TempDir dir;
	const std::string name = GENERATE("file", u8"\u00e9-\u97f3");
	CAPTURE(name);
	const std::filesystem::path from = dir.path() / std::filesystem::u8path("from-" + name + ".bin");
	const std::filesystem::path to = dir.path() / std::filesystem::u8path("to-" + name + ".bin");
	const auto writeText = [](const std::filesystem::path& file, const std::string& text)
	{
		std::ofstream out(file, std::ios::binary);
		out << text;
	};
	writeText(from, "new");
	writeText(to, "old");
	CHECK(detail::replaceFile(utf8(from), utf8(to)));
	CHECK(detail::lastReplacePath() == detail::ReplacePath::Rename);
	CHECK(test::readText(to) == "new");
	CHECK_FALSE(std::filesystem::exists(from));
	// A file that isn't there is reported through lastError(), with its cause on every platform (#1483).
	CHECK_FALSE(detail::replaceFile(utf8(from), utf8(to)));
	CHECK(detail::lastError() == std::generic_category().message(ENOENT));
}

TEST_CASE("opening a missing file names its cause", "[integration]")
{
	// Windows opens through its own API, whose error codes lastError() has to translate (#1483).
	const test::TempDir dir;
	CHECK_FALSE(detail::openFile(utf8(dir.path() / "missing.bin"), "rb"));
	CHECK(detail::lastError() == std::generic_category().message(ENOENT));
	CHECK_FALSE(detail::openFile(utf8(dir.path() / "missing" / "file.bin"), "rb"));
	CHECK(detail::lastError() == std::generic_category().message(ENOENT));
}

TEST_CASE("replaceFile replaces a file a reader has open, on Windows too", "[integration]")
{
	// The POSIX-semantic rename behind replaceFile takes the place of a file whose handles share deletion, which the
	// classic rename refuses on Windows (#1387): the reader in the old file reads on, and the name is never missing.
	const test::TempDir dir;
	const std::filesystem::path from = dir.path() / "from.bin";
	const std::filesystem::path to = dir.path() / "to.bin";
	{
		std::ofstream out(to, std::ios::binary);
		out << "old";
	}
	{
		std::ofstream out(from, std::ios::binary);
		out << "new";
	}
	const detail::File reader = detail::openFile(utf8(to), "rb");
	REQUIRE(reader);
	CHECK(detail::replaceFile(utf8(from), utf8(to)));
#ifdef _WIN32
	// The classic rename can't have done this over the open reader: the POSIX-semantic one took its place.
	CHECK(detail::lastReplacePath() == detail::ReplacePath::PosixRename);
#endif
	CHECK(test::readText(to) == "new");
	CHECK_FALSE(std::filesystem::exists(from));
	// The held reader reads the old file on.
	char buffer[4] = {};
	CHECK(std::fread(buffer, 1, 3, reader.get()) == 3);
	CHECK(std::string(buffer, 3) == "old");
	CHECK(std::distance(std::filesystem::directory_iterator(dir.path()), std::filesystem::directory_iterator()) == 1);
}

TEST_CASE("the aside replacement leaves the old file when the new one can't take its place", "[integration]")
{
	// The Windows fallback for replacing a file that a reader has open, which the classic and the POSIX-semantic
	// rename both refuse there: move the old file aside, which works while its handles share deletion, put the new
	// file in its place and end the aside (#963). When the new file can't take the place, the old one has to come
	// back (#1387).
	const test::TempDir dir;
	const std::string name = GENERATE("file", u8"\u00e9-\u97f3");
	CAPTURE(name);
	const std::filesystem::path oldPath = dir.path() / std::filesystem::u8path(name + ".bin");
	const std::filesystem::path asidePath = dir.path() / std::filesystem::u8path(name + ".bin.aside");
	const std::filesystem::path newPath = dir.path() / std::filesystem::u8path("new-" + name + ".bin");
	{
		std::ofstream out(oldPath, std::ios::binary);
		out << "old";
	}
	const detail::File reader = detail::openFile(utf8(oldPath), "rb");
	REQUIRE(reader);

	// Nothing to move into place, while a reader is in the old file.
	CHECK_FALSE(detail::replaceFileMovingAside(utf8(newPath), utf8(oldPath), utf8(asidePath)));
	CHECK(test::readText(oldPath) == "old");
	CHECK_FALSE(std::filesystem::exists(asidePath));

	// A real new file replaces the old one and leaves nothing behind.
	{
		std::ofstream out(newPath, std::ios::binary);
		out << "new";
	}
	CHECK(detail::replaceFileMovingAside(utf8(newPath), utf8(oldPath), utf8(asidePath)));
	CHECK(test::readText(oldPath) == "new");
	CHECK_FALSE(std::filesystem::exists(asidePath));
	CHECK_FALSE(std::filesystem::exists(newPath));

	// The held reader reads the old file through it all.
	char buffer[4] = {};
	CHECK(detail::seekFile(reader.get(), 0, SEEK_SET));
	CHECK(std::fread(buffer, 1, 3, reader.get()) == 3);
	CHECK(std::string(buffer, 3) == "old");
	CHECK(std::distance(std::filesystem::directory_iterator(dir.path()), std::filesystem::directory_iterator()) == 1);
}

TEST_CASE("a failed aside replacement names its cause", "[integration]")
{
	// The renames report the system's own error codes, on Windows not C library ones: lastError() has to name the
	// cause, not whatever C library error shares the Windows code's number (#1446).
	const test::TempDir dir;
	const std::filesystem::path newPath = dir.path() / "new.bin";
	{
		std::ofstream out(newPath, std::ios::binary);
		out << "new";
	}
	// A folder that isn't there: ERROR_PATH_NOT_FOUND (3) on Windows, ESRCH's number.
	const std::filesystem::path missing = dir.path() / "missing" / "file.bin";
	CHECK_FALSE(detail::replaceFileMovingAside(utf8(newPath), utf8(missing), utf8(missing) + ".aside"));
	CHECK(detail::lastError() == std::generic_category().message(ENOENT));
#ifdef _WIN32
	// A writer whose handle doesn't share deletion keeps the old file from moving aside: ERROR_SHARING_VIOLATION (32),
	// EPIPE's number.
	const std::filesystem::path oldPath = dir.path() / "file.bin";
	{
		std::ofstream out(oldPath, std::ios::binary);
		out << "old";
	}
	std::ofstream writer(oldPath, std::ios::binary | std::ios::app);
	REQUIRE(writer);
	CHECK_FALSE(detail::replaceFileMovingAside(utf8(newPath), utf8(oldPath), utf8(oldPath) + ".aside"));
	CHECK(detail::lastError() == std::generic_category().message(EACCES));
#endif
}

TEST_CASE("the decoders leave the files that the readers hand them open", "[integration]")
{
	// The decoders close a file at the end if their read callback is the one for files they open themselves, which
	// they tell by its address. MSVC's identical code folding gives the readers' callback, with the same code, that
	// address in Release builds: the decoder closed the reader's file, and the reader closed it again, by then maybe a
	// file that another thread had just opened, which then failed with "invalid argument".
	const test::TempDir dir;
	const std::string wav = utf8(dir.path() / "test.wav");
	const std::string flac = utf8(dir.path() / "test.flac");
	writeFile(wav, testSignal(1, 48000, 1000), {});
	WriteOptions flacOptions;
	flacOptions.format = AudioFormat::Flac;
	flacOptions.sampleFormat = SampleFormat::Int16;
	writeFile(flac, testSignal(1, 48000, 1000), flacOptions);
	const auto stillOpen = [](std::FILE* file) { return detail::seekFile(file, 0, SEEK_SET); };
	{
		const detail::File file = detail::openFile(wav, "rb");
		drwav decoder{};
		REQUIRE(drwav_init(&decoder, readCallback, seekCallback<drwav_seek_origin>, tellCallback<drwav_int64>,
					file.get(), nullptr) == DRWAV_TRUE);
		drwav_uninit(&decoder);
		CHECK(stillOpen(file.get()));
	}
	{
		const detail::File file = detail::openFile(flac, "rb");
		drflac* const decoder = drflac_open(
			readCallback, seekCallback<drflac_seek_origin>, tellCallback<drflac_int64>, file.get(), nullptr);
		REQUIRE(decoder != nullptr);
		drflac_close(decoder);
		CHECK(stillOpen(file.get()));
	}
	{
		const detail::File file = detail::openFile(dataFile("sine440.mp3"), "rb");
		drmp3 decoder{};
		REQUIRE(drmp3_init(&decoder, readCallback, seekCallback<drmp3_seek_origin>, tellCallback<drmp3_int64>, nullptr,
					file.get(), nullptr) == DRMP3_TRUE);
		drmp3_uninit(&decoder);
		CHECK(stillOpen(file.get()));
	}
}

// Stand-ins for the excluded decoder functions, which take anything and return nothing: a declared function is a
// better match, and it returns something. They are only ever named in decltype, so they are never defined, and they
// have external linkage: compilers warn about an internal function that is never defined or emitted, but not about an
// external one.
namespace stand_ins
{
	// NOLINTBEGIN(readability-identifier-naming): the names of the decoder functions these stand in for
	void drwav_init_file(...);
	void drflac_open_file(...);
	void drmp3_init_file(...);
	// NOLINTEND(readability-identifier-naming)
}

TEST_CASE("every file sees decoders without dr_libs file functions", "[unit]")
{
	// The decoders library disables dr_libs' stdio functions. Its configuration is part of the library's interface: the
	// readers and these tests see the same headers, so calling an excluded function fails when compiling, not only when
	// linking. The using-directive finds the stand-ins together with any decoder declarations in the global namespace.
	using namespace stand_ins;
	STATIC_REQUIRE(std::is_void_v<decltype(drwav_init_file(static_cast<drwav*>(nullptr), "", nullptr))>);
	STATIC_REQUIRE(
		std::is_void_v<decltype(drflac_open_file("", static_cast<const drflac_allocation_callbacks*>(nullptr)))>);
	STATIC_REQUIRE(std::is_void_v<decltype(drmp3_init_file(static_cast<drmp3*>(nullptr), "", nullptr))>);
}

TEST_CASE("paths with non-ASCII characters work", "[integration]")
{
	const test::TempDir dir;
	const std::filesystem::path folder = dir.path() / std::filesystem::u8path(u8"Prüfung 日本");
	std::filesystem::create_directories(folder);
	const std::string path = utf8(folder / std::filesystem::u8path(u8"Stimme ä.wav"));
	const test::Audio audio = testSignal(2, 48000, 500);
	writeFile(path, audio, {});
	CHECK(test::compareAudio(readAll(path), audio, 1.01f / 8388608.0f).equal);
}

TEST_CASE("files that can't be read say why", "[integration]")
{
	const test::TempDir dir;
	const std::string missing = utf8(dir.path() / "missing.wav");
	CHECK_THROWS_WITH(AudioFileReader::open(missing), ContainsSubstring("missing.wav"));

	const std::string text = utf8(dir.path() / "notes.wav");
	std::ofstream(std::filesystem::u8path(text)) << "This is not audio, but it is long enough to be checked.";
	CHECK_THROWS_WITH(AudioFileReader::open(text), ContainsSubstring("not a supported audio file"));

	const std::string truncated = utf8(dir.path() / "truncated.wav");
	std::ofstream(std::filesystem::u8path(truncated), std::ios::binary) << "RIFF....WAVEfmt ";
	CHECK_THROWS_AS(AudioFileReader::open(truncated), AudioFileError);
}

TEST_CASE("a FLAC file that can't be created releases its encoder", "[integration]")
{
	// Only the leak sanitizer (CI's asan-ubsan job) checks that the encoder is released; without it this passes with or
	// without the fix, so it isn't redundant with the other error tests.
	const test::TempDir dir;
	const std::string path = utf8(dir.path() / "missing" / "out.flac");
	WriteOptions options;
	options.format = AudioFormat::Flac;
	options.sampleFormat = SampleFormat::Int16;
	CHECK_THROWS_AS(AudioFileWriter::create(path, options), AudioFileError);
}

TEST_CASE("formats and sample formats that can't be written are rejected", "[integration]")
{
	const test::TempDir dir;
	const std::string path = utf8(dir.path() / "out");
	const auto reject = [&path](AudioFormat format, SampleFormat sampleFormat)
	{
		WriteOptions options;
		options.format = format;
		options.sampleFormat = sampleFormat;
		CHECK_THROWS_AS(AudioFileWriter::create(path, options), AudioFileError);
	};
	reject(AudioFormat::Aiff, SampleFormat::Float32);
	reject(AudioFormat::Aiff, SampleFormat::Float64);
	reject(AudioFormat::Flac, SampleFormat::Float32);
	reject(AudioFormat::Flac, SampleFormat::Float64);
	reject(AudioFormat::Flac, SampleFormat::Int32);
	reject(AudioFormat::Aac, SampleFormat::Float32);
	const auto rejectOptions = [&path](AudioFormat format, void (*change)(WriteOptions&))
	{
		WriteOptions options;
		options.format = format;
		change(options);
		CHECK_THROWS_AS(AudioFileWriter::create(path, options), AudioFileError);
	};
	rejectOptions(AudioFormat::Mp3, [](WriteOptions& options) { options.channels = 3; });
	rejectOptions(AudioFormat::Mp3, [](WriteOptions& options) { options.sampleRate = 96000.0; });
	rejectOptions(AudioFormat::Mp3, [](WriteOptions& options) { options.mp3BitRate = 144; }); // only below 32 kHz
	rejectOptions(AudioFormat::Mp3, [](WriteOptions& options) { options.mp3BitRate = -1; });
	rejectOptions(AudioFormat::OggVorbis, [](WriteOptions& options) { options.channels = 9; });
	rejectOptions(AudioFormat::OggVorbis, [](WriteOptions& options) { options.sampleRate = 384000.0; });
	rejectOptions(AudioFormat::OggVorbis, [](WriteOptions& options) { options.oggQuality = 11; });
	rejectOptions(AudioFormat::OggVorbis, [](WriteOptions& options) { options.channelOrder = {0}; });
	rejectOptions(AudioFormat::OggVorbis, [](WriteOptions& options) { options.channelOrder = {1, 1}; });
	rejectOptions(AudioFormat::OggVorbis, [](WriteOptions& options) { options.channelOrder = {0, 2}; });
	rejectOptions(AudioFormat::Flac, [](WriteOptions& options) { options.tags.emplace(); });
	CHECK(!std::filesystem::exists(std::filesystem::u8path(path)));
	WriteOptions noChannels;
	noChannels.channels = 0;
	CHECK_THROWS_AS(AudioFileWriter::create(path, noChannels), AudioFileError);
	// One that only the FLAC encoder rejects, which closes the file then (once: the sanitizers would see a second).
	WriteOptions tooFast;
	tooFast.format = AudioFormat::Flac;
	tooFast.sampleFormat = SampleFormat::Int16;
	tooFast.sampleRate = 2000000.0;
	CHECK_THROWS_AS(AudioFileWriter::create(path, tooFast), AudioFileError);
}

TEST_CASE("media.add reads an audio file's sample rate, channels and length", "[integration]")
{
	const test::TempDir dir;
	const std::string path = utf8(dir.path() / "loop.wav");
	writeFile(path, testSignal(2, 44100, 4410), {});

	Engine engine;
	Client client(engine);
	const Result result = client.call("media.add", {{"path", path}});
	INFO(result.error);
	REQUIRE(result.ok());
	const Json& media = result.value.at("media");
	CHECK(media.at("sampleRate").get<double>() == 44100.0);
	CHECK(media.at("channels") == 2);
	CHECK(media.at("length") == 4410);

	const Result missing = client.call("media.add", {{"path", utf8(dir.path() / "gone.wav")}});
	CHECK_THAT(missing.error, ContainsSubstring("gone.wav"));
	const Result partial = client.call("media.add", {{"path", path}, {"sampleRate", 48000.0}});
	CHECK_THAT(partial.error, ContainsSubstring("together"));
}

TEST_CASE("a written file is taken once, and not after something else changed it", "[unit]")
{
	const test::TempDir dir;
	const std::filesystem::path file = dir.path() / "take.wav";
	const std::filesystem::path renamed = dir.path() / "renamed.wav";
	const WriteOptions options;
	const std::vector<float> silence(size_t{64} * 2, 0.0F);

	AudioFileWriter::create(file.u8string(), options)->write(silence.data(), 64); // closed by the destructor
	std::filesystem::rename(file, renamed);
	CHECK(!takeWrittenFile(file));
	CHECK(takeWrittenFile(renamed)); // known by itself, not by its name
	CHECK(!takeWrittenFile(renamed));

	AudioFileWriter::create(file.u8string(), options)->write(silence.data(), 64);
	std::ofstream(file, std::ios::app) << "changed";
	CHECK(!takeWrittenFile(file));

	std::ofstream(file) << "made by something else";
	CHECK(!takeWrittenFile(file));

	const auto write = [&] { AudioFileWriter::create(file.u8string(), options)->write(silence.data(), 64); };
	write();
	ageWrittenFiles();
	CHECK(takeWrittenFile(file, true));
	write();
	ageWrittenFiles();
	CHECK(!takeWrittenFile(file));
	CHECK(!takeWrittenFile(file, true)); // the note is forgotten all the same
	write();
	forgetOlderWrittenFile(file); // a newer note stays
	ageWrittenFiles();
	forgetOlderWrittenFile(file);
	CHECK(!takeWrittenFile(file, true));
}
