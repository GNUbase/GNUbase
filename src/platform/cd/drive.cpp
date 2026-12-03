// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/cd/drive.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include "platform/winutf8.h"

#include <ntddcdrm.h>
#include <winioctl.h>
#elif defined(__linux__)
#include <fcntl.h>
#include <linux/cdrom.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#endif

namespace gnubase::cd
{
	namespace
	{
#ifdef _WIN32
		constexpr size_t g_sectorBytes = static_cast<size_t>(g_framesPerSector) * 4;

		// A drive letter's device, opened for each call, so that a disc changed in between is read anew.
		class WindowsDrive final : public Drive
		{
		public:
			explicit WindowsDrive(std::string letter) : m_letter(std::move(letter)) {}

			std::string id() const override { return m_letter; }

			std::vector<Track> tracks() override
			{
				const Device device(m_letter);
				CDROM_TOC toc{};
				DWORD bytes = 0;
				if (DeviceIoControl(
						device.handle, IOCTL_CDROM_READ_TOC, nullptr, 0, &toc, sizeof(toc), &bytes, nullptr) == 0)
					throw std::runtime_error("can't read the disc in " + m_letter + ": is there an audio CD in it?");
				// The entries run from the first track to the last, followed by the lead-out.
				const auto sectorOf = [](const TRACK_DATA& entry)
				{ return ((((entry.Address[1] * 60) + entry.Address[2]) * 75) + entry.Address[3]) - 150; };
				std::vector<TocEntry> entries;
				const int count = toc.LastTrack - toc.FirstTrack + 1;
				for (int i = 0; i <= count && i < MAXIMUM_NUMBER_TRACKS; ++i)
					entries.push_back({toc.TrackData[i].TrackNumber, sectorOf(toc.TrackData[i]),
						i < count && (toc.TrackData[i].Control & 4) != 0});
				return audioTracks(entries);
			}

			void read(int64_t start, int sectors, int16_t* samples) override
			{
				const Device device(m_letter);
				RAW_READ_INFO info{};
				info.DiskOffset.QuadPart = start * 2048; // in the sectors of data CDs
				info.SectorCount = static_cast<ULONG>(sectors);
				info.TrackMode = CDDA;
				const auto size = static_cast<DWORD>(g_sectorBytes * static_cast<size_t>(sectors));
				DWORD bytes = 0;
				if (DeviceIoControl(device.handle, IOCTL_CDROM_RAW_READ, &info, sizeof(info), samples, size, &bytes,
						nullptr) == 0 ||
					bytes != size)
					throw std::runtime_error("can't read sector " + std::to_string(start) + " of " + m_letter);
			}

		private:
			struct Device
			{
				explicit Device(const std::string& letter)
					: handle(CreateFileW(wide("\\\\.\\" + letter).c_str(), GENERIC_READ,
						  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr))
				{
					if (handle == INVALID_HANDLE_VALUE)
						throw std::runtime_error("can't open the drive " + letter);
				}
				~Device() { CloseHandle(handle); }
				Device(const Device&) = delete;
				Device& operator=(const Device&) = delete;
				HANDLE handle;
			};

			std::string m_letter; // "D:"
		};
#elif defined(__linux__)
		// A device node such as /dev/sr0, opened for each call, so that a disc changed in between is read anew.
		class LinuxDrive final : public Drive
		{
		public:
			explicit LinuxDrive(std::string path) : m_path(std::move(path)) {}

			std::string id() const override { return m_path; }

			std::vector<Track> tracks() override
			{
				const Device device(m_path);
				cdrom_tochdr header{};
				if (ioctl(device.fd, CDROMREADTOCHDR, &header) != 0)
					throw std::runtime_error("can't read the disc in " + m_path + ": is there an audio CD in it?");
				const auto entry = [this, &device](int track)
				{
					cdrom_tocentry result{};
					result.cdte_track = static_cast<uint8_t>(track);
					result.cdte_format = CDROM_LBA;
					if (ioctl(device.fd, CDROMREADTOCENTRY, &result) != 0)
						throw std::runtime_error("can't read the table of contents of " + m_path);
					return result;
				};
				std::vector<TocEntry> entries;
				for (int number = header.cdth_trk0; number <= header.cdth_trk1; ++number)
				{
					const cdrom_tocentry track = entry(number);
					entries.push_back({number, track.cdte_addr.lba, (track.cdte_ctrl & CDROM_DATA_TRACK) != 0});
				}
				entries.push_back({CDROM_LEADOUT, entry(CDROM_LEADOUT).cdte_addr.lba, false});
				return audioTracks(entries);
			}

			void read(int64_t start, int sectors, int16_t* samples) override
			{
				const Device device(m_path);
				cdrom_read_audio request{};
				request.addr.lba = static_cast<int>(start);
				request.addr_format = CDROM_LBA;
				request.nframes = sectors;
				request.buf = reinterpret_cast<uint8_t*>(samples);
				if (ioctl(device.fd, CDROMREADAUDIO, &request) != 0)
					throw std::runtime_error(
						"can't read sector " + std::to_string(start) + " of " + m_path + ": " + std::strerror(errno));
			}

		private:
			struct Device
			{
				explicit Device(const std::string& path) : fd(open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC))
				{
					if (fd < 0)
						throw std::runtime_error("can't open the drive " + path + ": " + std::strerror(errno));
				}
				~Device() { close(fd); }
				Device(const Device&) = delete;
				Device& operator=(const Device&) = delete;
				int fd;
			};

			std::string m_path;
		};
#endif
	}

	std::vector<Track> audioTracks(const std::vector<TocEntry>& entries)
	{
		constexpr int64_t sessionGap = 11400; // sectors: lead-out 6750, lead-in 4500, pregap 150
		std::vector<Track> result;
		for (size_t i = 0; i + 1 < entries.size(); ++i)
			if (const TocEntry& entry = entries[i]; !entry.data)
			{
				const TocEntry& next = entries[i + 1];
				result.push_back({entry.number, entry.start, next.start - (next.data ? sessionGap : 0) - entry.start});
			}
		return result;
	}

	std::vector<std::shared_ptr<Drive>> drives()
	{
		std::vector<std::shared_ptr<Drive>> result;
#ifdef _WIN32
		const DWORD letters = GetLogicalDrives();
		for (char letter = 'A'; letter <= 'Z'; ++letter)
		{
			const std::string name = std::string(1, letter) + ":";
			if ((letters & (1U << static_cast<unsigned>(letter - 'A'))) != 0 &&
				GetDriveTypeW(wide(name + "\\").c_str()) == DRIVE_CDROM)
				result.push_back(std::make_shared<WindowsDrive>(name));
		}
#elif defined(__linux__)
		std::error_code error;
		std::vector<std::string> paths;
		for (const auto& entry : std::filesystem::directory_iterator("/dev", error))
			if (const std::string name = entry.path().filename().string(); name.size() > 2 &&
				name.compare(0, 2, "sr") == 0 && name.find_first_not_of("0123456789", 2) == std::string::npos)
				paths.push_back(entry.path().string());
		std::sort(paths.begin(), paths.end());
		result.reserve(paths.size());
		for (std::string& path : paths)
			result.push_back(std::make_shared<LinuxDrive>(std::move(path)));
#endif
		return result;
	}
}
