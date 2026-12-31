// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gnubase::engine::midi
{
	// The pictures that device panels use as their background (#877, the separate document MIDI Devices p. 12,
	// docs/features/midi-devices.md). They live in their own folder beside the user settings, as the presets do, so
	// that every device and every project shares them and a project never points into a file the user moves.

	// The folder of the pictures, beside the user settings: <settingsDirectory>/MIDI Device Bitmaps.
	std::filesystem::path bitmapsDirectory(const std::filesystem::path& settingsDirectory);

	// The largest picture that a panel takes, in bytes, and the largest side it may have in pixels: far more than a
	// panel's background needs (a panel is at most 4096 dp wide and high).
	inline constexpr uintmax_t g_maxBitmapBytes = uintmax_t{4} * 1024 * 1024;
	inline constexpr int g_maxBitmapSide = 8192;

	// What a picture is: its format, which is its file name's extension too, and its size in pixels.
	struct Picture
	{
		std::string format; // "png" or "bmp"
		int width = 0;
		int height = 0;
	};

	// What bytes are, or nullopt if GNUbase doesn't read them: a PNG whose chunks end with IEND, or a BMP whose
	// header and pixel data fit. These are the formats the UI decodes pictures with.
	std::optional<Picture> readPicture(const std::vector<uint8_t>& bytes);

	// Whether a name is a plain file name of the pictures' folder: a name of its own, without a folder part of any
	// kind, so that a name that a setup file brings can't write outside the folder. Also refuses the names that the
	// OS keeps for itself.
	bool isBitmapFileName(std::string_view name);

	// The name that a picture is kept under: the FNV-1a of its bytes in sixteen hexadecimal digits and its format's
	// extension. The same picture always gets the same name, so the folder keeps each picture once and a picture is
	// never overwritten by another one.
	std::string pictureFileName(const std::vector<uint8_t>& bytes, const Picture& picture);

	// Whether a name is one that pictureFileName gives: sixteen hexadecimal digits and .png or .bmp. A file of
	// another name in the folder is the user's, which midiDevice.bitmaps leaves out, and reading every picture of
	// the folder in full to find that out would cost up to 4 MiB apiece. A name with a ' would also break the RML
	// that offers the pictures.
	bool isPictureFileName(std::string_view name);

	// A picture's bytes in the folder, or nullopt if it isn't there.
	std::optional<std::vector<uint8_t>> readBitmap(const std::filesystem::path& folder, std::string_view name);

	// Writes a picture's bytes into the folder under name, which isBitmapFileName accepts and which is the name its
	// bytes have (pictureFileName), unless the folder has that name already: the same picture, so nothing changes.
	// Throws std::system_error if the folder can't be written.
	void storeBitmap(const std::filesystem::path& folder, std::string_view name, const std::vector<uint8_t>& bytes);
}
