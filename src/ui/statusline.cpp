// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/statusline.h"

#include "ui/localization.h"
#include "ui/stringtable.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/StringUtilities.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

namespace gnubase::ui
{
	namespace
	{
		Rml::ObserverPtr<Rml::Element> field(Rml::Element& root, const char* id)
		{
			Rml::Element* element = root.GetElementById(id);
			return element == nullptr ? Rml::ObserverPtr<Rml::Element>() : element->GetObserverPtr();
		}
	}

	StatusLine::StatusLine(EngineBinding& binding, const StringTable& strings, Rml::Element& root)
		: m_binding(binding), m_strings(strings), m_recordFormat(field(root, "record-format")),
		  m_lostDevice(field(root, "lost-device")), m_silentDevice(field(root, "silent-device")),
		  m_missingInput(field(root, "missing-input")), m_recordTime(field(root, "record-time")),
		  m_changed(binding.on("audio.changed", [this](const engine::Event& event) { show(event.data); }))
	{
		binding.send("audio.get", engine::Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (!alive.expired() && result.ok())
					show(result.value);
			});
		update();
	}

	void StatusLine::update()
	{
		// Only while it is shown, and one question at a time: each measures the disk (#645). Per status line, so that
		// the Max. Record Time window and the project window's both follow.
		if (!m_recordTime || !m_recordTime->IsVisible(true) || m_asking)
			return;
		m_asking = true;
		m_binding.sendQuietly("recording.remainingTime", engine::Json::object(),
			[this, alive = std::weak_ptr<bool>(m_alive)](const engine::Result& result)
			{
				if (alive.expired())
					return;
				m_asking = false;
				if (result.ok())
					showRecordTime(result.value);
			});
	}

	void StatusLine::showRecordTime(const engine::Json& time)
	{
		if (!m_recordTime)
			return;
		// "52 h 07 min", or under an hour "4 min 09 s"; "-" while no track would record.
		std::string text = "-";
		if (time.at("seconds").is_number())
		{
			const auto seconds = static_cast<int64_t>(time.at("seconds").get<double>());
			const auto twoDigits = [](int64_t value) { return (value < 10 ? "0" : "") + std::to_string(value); };
			if (seconds >= 3600)
				text = m_strings.text("maxRecordTime.hoursMinutes",
					{{"hours", std::to_string(seconds / 3600)}, {"minutes", twoDigits((seconds / 60) % 60)}});
			else
				text = m_strings.text("maxRecordTime.minutesSeconds",
					{{"minutes", std::to_string(seconds / 60)}, {"seconds", twoDigits(seconds % 60)}});
		}
		const std::string shown =
			Rml::StringUtilities::EncodeRml(m_strings.text("maxRecordTime.value", {{"time", text}}));
		if (m_recordTime->GetInnerRML() == shown)
			return;
		m_recordTime->SetInnerRML(shown);
		if (Rml::Context* context = m_recordTime->GetContext())
			context->RequestNextUpdate(0); // asked for once a second, quietly (EngineBinding::sendQuietly)
	}

	void StatusLine::show(const engine::Json& status)
	{
		if (m_recordFormat)
		{
			// "Record: 44.1 kHz - 24 bit", or "- 32 bit float"; the engine names bit depths int24 and float32.
			std::array<char, 32> rate{};
			std::snprintf(rate.data(), rate.size(), "%g", status.at("projectSampleRate").get<double>() / 1000.0);
			const std::string depth = status.at("recordBitDepth").get<std::string>();
			const bool floating = depth.rfind("float", 0) == 0;
			const std::string bits = m_strings.text(
				floating ? "statusLine.bitsFloat" : "statusLine.bits", {{"bits", depth.substr(floating ? 5 : 3)}});
			const std::string shown = Rml::StringUtilities::EncodeRml(
				m_strings.text("statusLine.recordFormat", {{"rate", rate.data()}, {"depth", bits}}));
			if (m_recordFormat->GetInnerRML() != shown)
				m_recordFormat->SetInnerRML(shown);
			const engine::Json& device = status.at("device");
			m_recordFormat->SetClass("mismatch", !device.is_null() && device.value("sampleRateMismatch", false));
		}
		if (m_lostDevice)
		{
			const engine::Json& lost = status.at("lost");
			m_lostDevice->SetClass("hidden", lost.is_null());
			if (!lost.is_null())
			{
				m_lostDevice->SetInnerRML(
					localizedRml(m_strings, "statusLine.deviceLost", {{"name", lost.at("name").get<std::string>()}}));
				// The id (WASAPI GUIDs, a CoreAudio UID) means little to users, but tells devices of one name apart. A
				// device without a name is shown by its id already.
				std::string title = lost.at("reason").get<std::string>();
				if (lost.at("name") != lost.at("device"))
					title += " (" + lost.at("device").get<std::string>() + ")";
				m_lostDevice->SetAttribute("title", title);
			}
		}
		// What is wrong with the device that plays, and why as the title.
		const auto showProblem = [this, &device = status.at("device")](
									 Rml::ObserverPtr<Rml::Element>& shown, const char* reason, const char* text)
		{
			if (!shown)
				return;
			const bool problem = !device.is_null() && device.at(reason).is_string();
			shown->SetClass("hidden", !problem);
			if (!problem)
				return;
			std::string name = device.value("name", std::string());
			if (name.empty())
				name = device.value("id", std::string());
			shown->SetInnerRML(localizedRml(m_strings, text, {{"name", name}}));
			shown->SetAttribute("title", device.at(reason).get<std::string>());
		};
		// It runs, but plays silence, e.g. as another client holds its driver at another rate (#422).
		showProblem(m_silentDevice, "silenceReason", "statusLine.deviceSilent");
		// Its input couldn't be opened, e.g. as another application holds it (#2935).
		showProblem(m_missingInput, "missingInputReason", "statusLine.missingInput");
	}
}
