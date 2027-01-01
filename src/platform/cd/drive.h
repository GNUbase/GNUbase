// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

// Audio CD drives (#479): the audio tracks of the disc in a drive and their sectors, read as they are. A sector holds
// 1/75 s of 44.1 kHz 16-bit stereo audio. Reading a drive is slow I/O: never on an audio thread.
namespace gnubase::cd
{
	inline constexpr int g_sampleRate = 44100;
	inline constexpr int g_framesPerSector = 588;   // stereo sample frames, 2352 bytes
	inline constexpr int64_t g_cacheSectors = 3566; // 8 MB, more than most drives cache (#2290)

	struct Track
	{
		int number = 0;      // as on the disc, 1 to 99
		int64_t start = 0;   // its first sector from the disc's start (LBA)
		int64_t sectors = 0; // how many it has
		std::string name;    // its title in the disc's CD-Text, UTF-8; empty without one
	};

	// An entry of a disc's table of contents: a track, or the lead-out that follows the last one.
	struct TocEntry
	{
		int number = 0;
		int64_t start = 0; // LBA
		bool data = false;
	};

	// The audio tracks of a table of contents whose last entry is the lead-out. A track runs to the next entry, except
	// that an audio track a data track follows ends 11400 sectors before it: on an enhanced CD that data track lies in
	// a second session, after the first one's lead-out, the second's lead-in and the data track's pregap.
	std::vector<Track> audioTracks(const std::vector<TocEntry>& entries);

	// The tracks' titles, by track number (0 is the album's), in the CD-Text packs that a drive reads from the lead-in:
	// 18 bytes each. The disc's first language only, and none for one in Japanese's two-byte characters.
	std::map<int, std::string> cdTextTitles(const uint8_t* packs, size_t size);

	class Drive
	{
	public:
		Drive() = default;
		virtual ~Drive() = default;
		Drive(const Drive&) = delete;
		Drive& operator=(const Drive&) = delete;

		// What the drive is chosen by and shown as, e.g. "D:" or "/dev/sr0".
		virtual std::string id() const = 0;

		// The audio tracks of the disc in the drive; data tracks are left out. Throws std::runtime_error without a
		// disc or if it can't be read.
		virtual std::vector<Track> tracks() = 0;

		// Reads sectors sectors from start (LBA) into samples: g_framesPerSector frames per sector, left and right
		// interleaved. At most 25 sectors at a time. Throws std::runtime_error.
		virtual void read(int64_t start, int sectors, int16_t* samples) = 0;

		// Opens the drive's tray. Throws std::runtime_error.
		virtual void eject() = 0;

		// Reads at up to so many times the speed the disc plays at; 0 is as fast as the drive can. The drive takes the
		// nearest speed it has, and one that can't change it stays as it is.
		virtual void setSpeed(int speed) = 0;

		// How many of the sectors read last the drive may answer a read of again from its cache instead of the disc:
		// secure mode reads this many others in between. 0 for a drive whose reads always come from the disc.
		virtual int64_t cacheSectors() const { return g_cacheSectors; }
	};

	// The OS's CD drives: Windows and Linux; none on macOS yet.
	std::vector<std::shared_ptr<Drive>> drives();
}
