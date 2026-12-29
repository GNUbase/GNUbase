// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>

// Writing a video file with its audio replaced (#198, reference manual pp. 1536-1538): the first video stream of a MOV
// or MP4 file is copied into a new MP4 file, and a stereo audio mixdown replaces the file's audio track. The video
// pictures are not decoded or re-encoded, so the source must be H.264 in a MOV or MP4 container (p. 1537).
// docs/features/video.md describes the feature. Everything here runs off the audio thread.
namespace gnubase::engine::detail
{
	// What replaces the audio of a video file: the source video file, an MP3 file that holds the new audio (encoded as
	// MPEG-1 Layer III at the project's sample rate), and where the MP4 goes.
	struct MovieAudioReplacement
	{
		std::string source;        // a MOV or MP4 file with an H.264 video stream
		std::string audio;         // an MP3 file, without tags, holding the stereo audio
		std::string target;        // the MP4 file to write
		double sampleRate = 0.0;   // the audio's and project's sample rate: 44100 or 48000
		int64_t audioFrames = 0;   // the audio's frames, as decoded, from the MP3's encoder delay on
		double delaySeconds = 0.0; // where in the video the audio starts (the video event's offset, p. 1534)
		bool overwrite = false;    // replace target when it exists
	};

	// Writes a copy of source with its audio replaced by audio, into target, as an MP4 file. The video stream is
	// copied without re-encoding; the resulting file is as long as the source video. The audio track plays the first
	// audioFrames frames of the audio, from delaySeconds into the video, and ends at the video's end. Returns the
	// frames the audio track plays. Throws AudioFileError, and leaves no file at target, on failure.
	int64_t replaceMovieAudio(const MovieAudioReplacement& replacement);
}
