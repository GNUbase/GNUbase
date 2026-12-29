// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/videoplayer.h"

#include "ui/stringtable.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>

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
		// The frame follows the project, including undo and redo and the steps that change nothing videoEvent.* names,
		// and the playback position through the watch below.
		for (const char* name : {"history.changed", "project.reset"})
			m_subscriptions.push_back(
				m_binding.on(name, [this](const engine::Event&) { showFrame(m_playbackPosition()); }));
		m_subscriptions.push_back(m_binding.on("settings.changed",
			[this](const engine::Event& event)
			{
				if (event.data.at("values").contains("video.settings"))
					applySettings();
			}));
		m_watch = m_binding.watch(m_area, m_playbackPosition,
			[this, alive = std::weak_ptr<bool>(m_alive)](int64_t position)
			{
				if (!alive.expired())
					showFrame(position);
				return false;
			});
		applySettings();
		showFrame(m_playbackPosition());
	}

	VideoPlayer::~VideoPlayer()
	{
		*m_alive = false;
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
				const std::string text =
					m_playing ? frame.at("timecode").get<std::string>() : m_strings.text("videoPlayer.noVideo");
				bool changed = false;
				if (!m_textShown || m_timecodeText != text)
				{
					m_textShown = true;
					m_timecodeText = text;
					m_timecode->SetInnerRML(text);
					changed = true;
				}
				if (updateTimecodeClass())
					changed = true;
				if (changed)
				{
					if (Rml::Context* context = m_timecode->GetContext())
						context->RequestNextUpdate(0);
				}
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
				const bool changed = updateTimecodeClass();
				if (changed)
				{
					if (Rml::Context* context = m_timecode != nullptr ? m_timecode->GetContext() : nullptr)
						context->RequestNextUpdate(0);
				}
				showFrame(m_playbackPosition());
			});
	}

	bool VideoPlayer::updateTimecodeClass()
	{
		if (m_timecode == nullptr)
			return false;
		std::string className;
		if (!m_playing)
			className = "idle";
		else if (!m_showTimecode)
			className = "hidden";
		else
			className = m_timecodePosition;
		if (className == m_timecodeClass)
			return false;
		m_timecodeClass = std::move(className);
		m_timecode->SetAttribute("class", m_timecodeClass);
		return true;
	}
}
