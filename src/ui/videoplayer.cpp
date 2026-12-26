// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/videoplayer.h"

#include "ui/stringtable.h"

#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Event.h>

#include <string>
#include <utility>

namespace gnubase::ui
{
	VideoPlayer::VideoPlayer(EngineBinding& binding, const StringTable& strings, Rml::ElementDocument& document,
		std::function<int64_t()> playbackPosition)
		: m_binding(binding), m_strings(strings), m_playbackPosition(std::move(playbackPosition))
	{
		m_area = document.GetElementById("video-area");
		m_timecode = document.GetElementById("video-timecode");
		if (m_area != nullptr)
			m_area->AddEventListener("contextmenu", this);
		// The frame follows the cursor and, while it plays, the playback position (the watch below), like the
		// transport bar's time display does.
		m_subscriptions.push_back(
			m_binding.on("transport.changed", [this](const engine::Event&) { showFrame(m_playbackPosition()); }));
		for (const char* name : {"videoEvent.added", "videoEvent.changed", "videoEvent.removed"})
			m_subscriptions.push_back(
				m_binding.on(name, [this](const engine::Event&) { showFrame(m_playbackPosition()); }));
		m_subscriptions.push_back(m_binding.on("video.changed", [this](const engine::Event&) { applySettings(); }));
		m_watch = m_binding.watch(m_area, m_playbackPosition,
			[this, alive = std::weak_ptr<bool>(m_alive)](int64_t position)
			{
				if (!alive.expired())
					showFrame(position);
				return true;
			});
		applySettings();
		showFrame(m_playbackPosition());
	}

	VideoPlayer::~VideoPlayer()
	{
		*m_alive = false;
		if (m_area != nullptr)
			m_area->RemoveEventListener("contextmenu", this);
	}

	void VideoPlayer::ProcessEvent(Rml::Event& event)
	{
		if (event.GetType() == "contextmenu" && event.GetTargetElement() == m_area)
			event.StopPropagation(); // the document's contextmenu attribute shows the menu
	}

	void VideoPlayer::showFrame(int64_t position)
	{
		m_binding.sendQuietly("video.frameAt", engine::Json{{"position", position}},
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok() || m_timecode == nullptr)
					return;
				const engine::Json frame = result.value;
				m_playing = !frame.at("event").is_null();
				if (!m_playing)
					m_timecode->SetInnerRML(m_strings.text("videoPlayer.noVideo"));
				else
					m_timecode->SetInnerRML(frame.at("timecode").get<std::string>());
				updateTimecodeClass();
			});
	}

	void VideoPlayer::applySettings()
	{
		m_binding.sendQuietly("video.get", engine::Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired() || !result.ok())
					return;
				m_showTimecode = result.value.at("showTimecode").get<bool>();
				m_timecodePosition = result.value.at("timecodePosition").get<std::string>();
				updateTimecodeClass();
				showFrame(m_playbackPosition());
			});
	}

	void VideoPlayer::updateTimecodeClass()
	{
		if (m_timecode == nullptr)
			return;
		if (!m_playing)
			m_timecode->SetAttribute("class", "idle");
		else if (!m_showTimecode)
			m_timecode->SetAttribute("class", "hidden");
		else
			m_timecode->SetAttribute("class", m_timecodePosition);
	}
}
