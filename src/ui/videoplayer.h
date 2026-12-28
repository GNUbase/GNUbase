// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/enginebinding.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// The video player window (#198, reference manual p. 1533): Studio > Video Player opens it. It shows the frame of the
// video that plays at the project cursor, with its timecode when the video settings (video.get) say so, and its
// context menu sets the window's size and aspect ratio mode. Decoding the pictures needs a codec library Kuhbeat
// doesn't have yet, so the frame area says that the picture can't be shown yet; the frame number and timecode come
// from video.frameAt. docs/features/video.md describes the feature.

namespace Rml
{
	class Element;
	class ElementDocument;
}

namespace gnubase::ui
{
	class StringTable;

	class VideoPlayer final
	{
	public:
		VideoPlayer(EngineBinding& binding, const StringTable& strings, Rml::ElementDocument& document,
			std::function<int64_t()> playbackPosition);
		~VideoPlayer();
		VideoPlayer(const VideoPlayer&) = delete;
		VideoPlayer& operator=(const VideoPlayer&) = delete;
		VideoPlayer(VideoPlayer&&) = delete;
		VideoPlayer& operator=(VideoPlayer&&) = delete;

	private:
		// Asks video.frameAt where the position is and shows the frame's timecode, or the no-video text.
		void showFrame(int64_t position);
		// Reads video.get and applies what the window shows from it: the timecode's visibility and position.
		void applySettings();
		// The class the timecode element shows at: hidden, a corner, or idle when no video plays. Returns whether the
		// class changed.
		bool updateTimecodeClass();

		EngineBinding& m_binding;
		const StringTable& m_strings;
		Rml::Element* m_area = nullptr;     // the frame area, where the picture goes
		Rml::Element* m_timecode = nullptr; // the timecode display
		std::function<int64_t()> m_playbackPosition;
		std::vector<Subscription> m_subscriptions; // the events the window follows
		std::optional<Subscription> m_watch;       // the playback position, so the frame follows it while it plays
		std::shared_ptr<bool> m_alive = std::make_shared<bool>(true); // callbacks check it: the window may close first
		bool m_showTimecode = false;
		bool m_playing = false;
		bool m_textShown = false;
		std::string m_timecodeText;
		std::string m_timecodeClass;
		std::string m_timecodePosition = "bottomRight";
	};
}
