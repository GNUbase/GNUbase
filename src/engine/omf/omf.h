// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

// OMF 1.0 and 2.0 files (Open Media Framework Interchange, reference manual pp. 1549-1551) as far as an import of audio
// events needs them: read() takes the tracks of a file's compositions with the clips on its audio tracks and the media
// they play, embedded in the file or referenced by path. The AAF reader (src/engine/aaf/aaf.h, #201) fills the same
// model, so the import commands work on either. The file is a Bento container: values stored anywhere in the
// file and a table of contents at its end that gives each object's properties, with their names as objects of their
// own. Only the command thread reads files. docs/features/omf.md has the details.
namespace gnubase::engine::omf
{
	struct Error : std::runtime_error
	{
		using std::runtime_error::runtime_error;
	};

	// A part of the file: where embedded media data are, for copyMedia().
	struct Piece
	{
		uint64_t offset = 0;
		uint64_t length = 0;
	};

	struct Media
	{
		std::string name;            // the source's name, empty without one
		std::vector<Piece> embedded; // the WAV or AIFF file's bytes in the exchange file, when it contains them
		std::string embeddedObject; // the container's storage with the embedded file's stream (AAF essence data object)
		std::string embeddedStream; // the container's stream with the embedded file's bytes (AAF essence data)
		std::string extension;      // of the embedded file: ".wav" or ".aif"
		std::vector<std::string> paths; // where the file was when the file was written, for media not embedded

		bool hasEmbedded() const { return !embedded.empty() || !embeddedStream.empty(); }
	};

	// The gain a clip plays with at a time, in seconds from the composition's start.
	struct GainPoint
	{
		double time = 0.0;
		double gain = 1.0;
	};

	// A clip on an audio track: times in seconds. A video track's only have a position, a length and a name.
	struct Clip
	{
		double position = 0.0; // from the composition's start
		double length = 0.0;
		double offset = 0.0; // into the media
		size_t media = 0;    // in File::media
		// Its fades (the source clip's FadeInLength and FadeOutLength, or a dissolve from or to a filler), 0 for none,
		// and whether they are fades of the power (FadeType LinearPower) rather than of the amplitude.
		double fadeIn = 0.0;
		double fadeOut = 0.0;
		bool fadeInPower = false;
		bool fadeOutPower = false;
		std::string name;            // of the mob it refers to, empty without one
		std::vector<GainPoint> gain; // its volume (Mono Audio Gain), in straight lines; one point for a constant one
		bool transition = false;     // a transition from the clip right before overlaps it and this one
		bool dissolve = false;       // which fades them itself, instead of mixing them with their own fades
	};

	// The timecode of a composition's start: frames counted at fps, which drop-frame numbers may label.
	struct StartTimecode
	{
		int64_t frame = 0;
		int fps = 25;
		bool drop = false;
		bool pullDown = false; // the frames run 0.1 % slow
	};

	struct Track
	{
		std::string name;                   // empty without one
		std::string kind;                   // "audio", "video" or "other", which has no clips
		std::optional<StartTimecode> start; // the composition's, if it has a timecode track
		std::vector<Clip> clips;
	};

	struct File
	{
		std::vector<Track> tracks; // of every composition in the file, in the order of the file
		std::vector<Media> media;  // those the clips play first, then the other audio media files
	};

	// Throws Error for files that aren't OMF files or are damaged.
	File read(const std::filesystem::path& path);
	// Writes the embedded media file of media, read from the OMF file at path, to target. Throws Error.
	void copyMedia(const std::filesystem::path& path, const Media& media, const std::filesystem::path& target);
}
