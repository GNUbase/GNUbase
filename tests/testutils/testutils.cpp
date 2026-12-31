// SPDX-License-Identifier: GPL-3.0-or-later
#include "testutils/testutils.h"

#include "engine/engine.h"
#include "engine/plugins/pluginmanager.h"
#include "platform/midi/port.h"

#include <miniz.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/stat.h>
#include <sys/wait.h>
#endif
#ifdef __APPLE__
#include <fcntl.h>
#include <sys/param.h>
#endif

namespace
{
	// Tests never scan the machine's installed plugin folders: the switch makes pluginFolders leave out the OS's
	// standard folders and CLAP_PATH on every platform, so a scan without paths sees only the folders the test sets in
	// plugins.folders and the caller names, not what the user has installed.
	// Nor do their engines use the machine's MIDI ports: every engine with an open input is a port of the ALSA
	// sequencer to the others, so tests running at the same time sent each other midi.changed, which redraws every
	// window and refills the inspector. The backends' own tests make their backend themselves.
	struct Isolated
	{
		Isolated() noexcept
		{
			for (const char* const name :
				{gnubase::engine::plugins::g_noStandardPluginFoldersVariable, gnubase::midi::g_noSystemMidiVariable})
#ifdef _WIN32
				_putenv_s(name, "1");
#else
				setenv(name, "1", 1);
#endif
		}
	};
	const Isolated g_isolated;
}

namespace gnubase::test
{
	TempDir::TempDir()
	{
		std::random_device random;
		do
			m_path = std::filesystem::temp_directory_path() / ("gnubase-test-" + std::to_string(random()));
		while (!std::filesystem::create_directory(m_path));
	}

	// NOLINTNEXTLINE(bugprone-exception-escape): only std::bad_alloc could escape, which ends the test run anyway
	TempDir::~TempDir()
	{
		std::error_code ignored;
		std::filesystem::remove_all(m_path, ignored);
	}

	AudioDiff compareAudio(const Audio& actual, const Audio& expected, float tolerance)
	{
		AudioDiff diff;
		std::ostringstream report;

		if (actual.channels != expected.channels || actual.sampleRate != expected.sampleRate ||
			actual.samples.size() != expected.samples.size())
		{
			diff.equal = false;
			report << "format differs: actual " << actual.channels << " ch, " << actual.sampleRate << " Hz, "
				   << actual.frames() << " frames; expected " << expected.channels << " ch, " << expected.sampleRate
				   << " Hz, " << expected.frames() << " frames";
			diff.report = report.str();
			return diff;
		}

		size_t mismatches = 0;
		size_t maxIndex = 0;
		for (size_t i = 0; i < actual.samples.size(); ++i)
		{
			const float difference = std::abs(actual.samples[i] - expected.samples[i]);
			if (difference <= tolerance) // false for NaN, so NaN always counts as a mismatch
				continue;
			if (mismatches++ == 0)
				diff.firstMismatch = i;
			if (difference > diff.maxDifference)
			{
				diff.maxDifference = difference;
				maxIndex = i;
			}
		}
		if (mismatches == 0)
			return diff;

		const auto channels = static_cast<size_t>(actual.channels);
		const auto describe = [&](size_t i)
		{
			const size_t frame = i / channels;
			std::ostringstream s;
			s << "sample " << i << " (frame " << frame << ", channel " << i % channels << ", "
			  << static_cast<double>(frame) / actual.sampleRate << " s): actual " << actual.samples[i] << ", expected "
			  << expected.samples[i];
			return s.str();
		};

		diff.equal = false;
		report << mismatches << " of " << actual.samples.size() << " samples differ by more than " << tolerance
			   << ". First: " << describe(diff.firstMismatch) << ". Largest difference " << diff.maxDifference << " ("
			   << 20.0 * std::log10(diff.maxDifference) << " dB) at " << describe(maxIndex) << ".";
		diff.report = report.str();
		return diff;
	}

	// WAV fields are little-endian, like every platform GNUbase targets, so values are written and read as they are.
	namespace
	{
		template <typename T> void put(std::ostream& out, T value)
		{
			out.write(reinterpret_cast<const char*>(&value), sizeof(value));
		}

		template <typename T> T get(std::istream& in)
		{
			T value{};
			in.read(reinterpret_cast<char*>(&value), sizeof(value));
			return value;
		}

		constexpr uint16_t g_formatFloat = 3; // WAVE_FORMAT_IEEE_FLOAT
	}

	void writeWav(const std::filesystem::path& file, const Audio& audio)
	{
		std::filesystem::create_directories(file.parent_path());
		std::ofstream out(file, std::ios::binary);
		if (!out)
			throw std::runtime_error("cannot write " + file.string());

		const auto channels = static_cast<uint16_t>(audio.channels);
		const auto rate = static_cast<uint32_t>(audio.sampleRate);
		const auto dataBytes = static_cast<uint32_t>(audio.samples.size() * sizeof(float));

		out.write("RIFF", 4);
		put<uint32_t>(out, 4 + (8 + 18) + (8 + 4) + (8 + dataBytes));
		out.write("WAVE", 4);

		out.write("fmt ", 4);
		put<uint32_t>(out, 18);
		put<uint16_t>(out, g_formatFloat);
		put<uint16_t>(out, channels);
		put<uint32_t>(out, rate);
		put<uint32_t>(out, rate * channels * 4u);
		put<uint16_t>(out, static_cast<uint16_t>(channels * 4u));
		put<uint16_t>(out, 32);
		put<uint16_t>(out, 0); // no extension

		out.write("fact", 4); // required for non-PCM formats
		put<uint32_t>(out, 4);
		put<uint32_t>(out, static_cast<uint32_t>(audio.frames()));

		out.write("data", 4);
		put<uint32_t>(out, dataBytes);
		out.write(reinterpret_cast<const char*>(audio.samples.data()), dataBytes);
		if (!out)
			throw std::runtime_error("cannot write " + file.string());
	}

	Audio readWav(const std::filesystem::path& file)
	{
		std::ifstream in(file, std::ios::binary);
		char id[4] = {};
		const auto readId = [&] { return static_cast<bool>(in.read(id, 4)); };

		const bool isWav =
			readId() && std::memcmp(id, "RIFF", 4) == 0 && in.ignore(4) && readId() && std::memcmp(id, "WAVE", 4) == 0;
		if (!isWav)
			throw std::runtime_error(file.string() + " is not a WAV file");

		Audio audio;
		bool haveFormat = false;
		while (readId())
		{
			const auto size = get<uint32_t>(in);
			if (std::memcmp(id, "fmt ", 4) == 0)
			{
				const auto format = get<uint16_t>(in);
				audio.channels = get<uint16_t>(in);
				audio.sampleRate = static_cast<int>(get<uint32_t>(in));
				in.ignore(6); // byte rate, block align
				const auto bits = get<uint16_t>(in);
				if (format != g_formatFloat || bits != 32)
					throw std::runtime_error(file.string() + ": only 32-bit float WAV files are supported");
				in.ignore(size - 16 + (size & 1));
				haveFormat = true;
			}
			else if (std::memcmp(id, "data", 4) == 0)
			{
				if (!haveFormat)
					throw std::runtime_error(file.string() + ": data chunk before fmt chunk");
				audio.samples.resize(size / sizeof(float));
				in.read(reinterpret_cast<char*>(audio.samples.data()), static_cast<std::streamsize>(size));
				if (!in)
					throw std::runtime_error(file.string() + ": truncated data chunk");
				return audio;
			}
			else
			{
				in.ignore(size + (size & 1));
			}
		}
		throw std::runtime_error(file.string() + " has no data chunk");
	}

	AudioDiff compareWithGolden(const std::filesystem::path& goldenDir, const std::filesystem::path& outputDir,
		const std::string& name, const Audio& actual, float tolerance, bool update)
	{
		const auto golden = goldenDir / (name + ".wav");
		const auto actualFile = outputDir / (name + ".actual.wav");
		const std::string accept = " Run with GNUBASE_UPDATE_GOLDEN=1 to accept the actual audio.";

		if (update)
		{
			writeWav(golden, actual);
			return {};
		}

		if (!std::filesystem::exists(golden))
		{
			writeWav(actualFile, actual);
			AudioDiff diff;
			diff.equal = false;
			diff.report = "golden file " + golden.string() + " does not exist; actual audio written to " +
				actualFile.string() + "." + accept;
			return diff;
		}

		const Audio expected = readWav(golden);
		AudioDiff diff = compareAudio(actual, expected, tolerance);
		if (diff.equal)
			return diff;

		writeWav(actualFile, actual);
		diff.report += " Golden file: " + golden.string() + ". Actual audio: " + actualFile.string() + ".";
		if (actual.samples.size() == expected.samples.size() && actual.channels == expected.channels &&
			actual.sampleRate == expected.sampleRate)
		{
			Audio difference = actual;
			for (size_t i = 0; i < difference.samples.size(); ++i)
				difference.samples[i] = actual.samples[i] - expected.samples[i];
			const auto diffFile = outputDir / (name + ".diff.wav");
			writeWav(diffFile, difference);
			diff.report += " Difference: " + diffFile.string() + ".";
		}
		diff.report += accept;
		return diff;
	}

	AudioDiff compareWithGolden(const std::string& name, const Audio& actual, float tolerance)
	{
		const char* update = std::getenv("GNUBASE_UPDATE_GOLDEN");
		return compareWithGolden(GNUBASE_GOLDEN_DIR, GNUBASE_TEST_OUTPUT_DIR, name, actual, tolerance,
			update != nullptr && std::string(update) == "1");
	}

	std::string compareTextWithGolden(const std::string& name, const std::string& actual)
	{
		const auto withoutReturns = [](std::string text)
		{
			text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
			return text;
		};
		const std::filesystem::path golden = std::filesystem::path(GNUBASE_GOLDEN_DIR) / (name + ".txt");
		const char* update = std::getenv("GNUBASE_UPDATE_GOLDEN");
		if (update != nullptr && std::string(update) == "1")
		{
			std::ofstream(golden, std::ios::binary) << withoutReturns(actual);
			return {};
		}
		if (std::filesystem::exists(golden) && withoutReturns(readText(golden)) == withoutReturns(actual))
			return {};
		const std::filesystem::path actualFile =
			std::filesystem::path(GNUBASE_TEST_OUTPUT_DIR) / (name + ".actual.txt");
		std::ofstream(actualFile, std::ios::binary) << actual;
		return "the text differs from the golden file " + golden.string() +
			" or it doesn't exist; actual text written to " + actualFile.string() +
			". Run with GNUBASE_UPDATE_GOLDEN=1 to accept it.";
	}

	namespace
	{
		bool isOpen(const std::filesystem::path& file)
		{
#ifdef _WIN32
			HANDLE handle =
				CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (handle == INVALID_HANDLE_VALUE)
				return GetLastError() == ERROR_SHARING_VIOLATION;
			CloseHandle(handle);
			return false;
#else
			std::error_code error;
			const std::filesystem::path wanted = std::filesystem::canonical(file, error);
			if (error)
				return false;
#ifdef __APPLE__
			const std::filesystem::path descriptors = "/dev/fd";
#else
			const std::filesystem::path descriptors = "/proc/self/fd";
#endif
			for (std::filesystem::directory_iterator it(descriptors, error), end; !error && it != end;
				it.increment(error))
			{
#ifdef __APPLE__
				std::array<char, MAXPATHLEN> path{};
				if (fcntl(std::stoi(it->path().filename().string()), F_GETPATH, path.data()) == 0 &&
					std::filesystem::path(path.data()) == wanted)
					return true;
#else
				std::error_code unreadable; // the iterator's own descriptor may be gone by now
				if (std::filesystem::read_symlink(it->path(), unreadable) == wanted)
					return true;
#endif
			}
			return false;
#endif
		}
	}

	bool waitUntilClosed(const std::filesystem::path& file, std::chrono::milliseconds timeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (isOpen(file))
		{
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		return true;
	}

	std::string readText(const std::filesystem::path& file)
	{
		const std::ifstream in(file, std::ios::binary);
		std::ostringstream text;
		text << in.rdbuf();
		return text.str();
	}

	std::vector<std::string> themes(const std::filesystem::path& resources)
	{
		std::vector<std::string> ids;
		for (const auto& entry : std::filesystem::directory_iterator(resources / "themes"))
			if (std::filesystem::is_regular_file(entry.path() / "theme.rcss"))
				ids.push_back(entry.path().filename().u8string());
		std::sort(ids.begin(), ids.end());
		return ids;
	}

	Unreadable::Unreadable(std::filesystem::path file)
		: m_file(std::move(file)), m_folder(std::filesystem::is_directory(m_file))
	{
#ifdef _WIN32
		// Unshared, also a folder (backup semantics), which then can't be listed either.
		HANDLE handle = CreateFileW(m_file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
		m_active = handle != INVALID_HANDLE_VALUE;
		m_handle = handle;
#else
		const auto readable = [this]
		{
			if (!m_folder)
				return std::ifstream(m_file).good();
			std::error_code error;
			const std::filesystem::directory_iterator listed(m_file, error);
			return !error;
		};
		m_active = ::chmod(m_file.c_str(), 0) == 0;
		if (m_active && readable())
			release(); // root reads anything
#endif
	}

	Unreadable::~Unreadable()
	{
		release();
	}

	void Unreadable::release()
	{
		if (!m_active)
			return;
		m_active = false;
#ifdef _WIN32
		CloseHandle(m_handle);
#else
		::chmod(m_file.c_str(), m_folder ? S_IRWXU : S_IRUSR | S_IWUSR);
#endif
	}

	std::filesystem::path outputDirectory()
	{
		return GNUBASE_TEST_OUTPUT_DIR;
	}

	int runCommand(const std::string& command)
	{
#ifdef _WIN32
		// cmd.exe removes the outer quotes. As UTF-16, so that paths with any characters come through.
		// NOLINTNEXTLINE(bugprone-command-processor): the tests' own commands
		return _wsystem(std::filesystem::u8path("\"" + command + "\"").wstring().c_str());
#else
		const int status = std::system(command.c_str()); // NOLINT(bugprone-command-processor): the tests' own commands
		return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
	}

	std::map<std::string, std::string> readZip(const std::string& path)
	{
		mz_zip_archive zip{};
		if (mz_zip_reader_init_file(&zip, path.c_str(), 0) == MZ_FALSE)
			throw std::runtime_error(path + " is not a zip archive");
		std::map<std::string, std::string> entries;
		for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i)
		{
			char name[512];
			mz_zip_reader_get_filename(&zip, i, name, sizeof name);
			size_t size = 0;
			void* data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
			if (data == nullptr)
			{
				mz_zip_reader_end(&zip);
				throw std::runtime_error(path + ": cannot read " + name);
			}
			entries[name] = std::string(static_cast<const char*>(data), size);
			mz_free(data);
		}
		mz_zip_reader_end(&zip);
		return entries;
	}

	void writeZip(const std::string& path, const std::map<std::string, std::string>& entries)
	{
		mz_zip_archive zip{};
		if (mz_zip_writer_init_file(&zip, path.c_str(), 0) == MZ_FALSE)
			throw std::runtime_error("cannot write " + path);
		bool written = true;
		for (const auto& [name, data] : entries)
			written = written &&
				mz_zip_writer_add_mem(&zip, name.c_str(), data.data(), data.size(), MZ_DEFAULT_LEVEL) != MZ_FALSE;
		written = written && mz_zip_writer_finalize_archive(&zip) != MZ_FALSE;
		mz_zip_writer_end(&zip);
		if (!written)
			throw std::runtime_error("cannot write " + path);
	}

	std::vector<uint8_t> fromBase64(const std::string& text)
	{
		const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		std::vector<uint8_t> bytes;
		uint32_t bits = 0;
		uint32_t count = 0;
		for (const char c : text)
		{
			if (c == '=')
				break;
			const size_t value = alphabet.find(c);
			if (value == std::string::npos)
				throw std::invalid_argument(std::string("not base64: ") + c);
			bits = (bits << 6U) | static_cast<uint32_t>(value);
			count += 6;
			if (count >= 8)
			{
				count -= 8;
				bytes.push_back(static_cast<uint8_t>(bits >> count));
			}
		}
		return bytes;
	}

	std::optional<nlohmann::json> waitForEvent(engine::Client& client, const std::string& name,
		const std::function<bool(const nlohmann::json&)>& match, std::chrono::milliseconds timeout)
	{
		const auto until = std::chrono::steady_clock::now() + timeout;
		while (std::chrono::steady_clock::now() < until)
		{
			const auto left =
				std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
			std::optional<engine::Message> message = client.wait(std::max(left, std::chrono::milliseconds(1)));
			if (!message)
				continue;
			if (auto* event = std::get_if<engine::Event>(&*message);
				event != nullptr && event->name == name && (!match || match(event->data)))
				return std::move(event->data);
		}
		return std::nullopt;
	}
}
