// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/Element.h>

#include <array>
#include <cstddef>
#include <optional>

namespace gnubase::ui
{
	class Curve;
	class RmlUi;
	class StringTable;

	// <eqdisplay>: the curve display of a channel's equalizer (reference manual p. 480, docs/features/widgets.md): the
	// response of the equalizer's bands and the low and high cuts that are on, over a logarithmic frequency axis, from
	// the coefficients the engine filters with (engine::eqResponse), with a point (.eq-point) for each band that is on.
	// A bypassed equalizer's curve is a second one, in the class bypassed. A click where no point is turns on the
	// nearest band that is off there, a drag moves a point's frequency and gain, only the gain with Ctrl (Cmd on
	// macOS), only the frequency with Alt, and the Q-factor with Shift, and a double click on a point turns its band
	// off. Each change shows at once and sends change with band (1 to 4), those of on, frequency, gain and q that
	// changed, and gesture, the same for a press and its drag. The attribute labels adds labels to the axes. While the
	// mouse is over it, .eq-readout shows the frequency there, the note it is and the gain.
	class EqDisplay final : public Rml::Element
	{
	public:
		explicit EqDisplay(const Rml::String& tag);
		~EqDisplay() override;
		EqDisplay(const EqDisplay&) = delete;
		EqDisplay& operator=(const EqDisplay&) = delete;
		EqDisplay(EqDisplay&&) = delete;
		EqDisplay& operator=(EqDisplay&&) = delete;

		// Shows the engine's settings. A band that the mouse holds keeps the mouse's until it lets go.
		void setSections(engine::ChannelSections sections, double sampleRate);

	private:
		void listen(Rml::Event& event);
		void press(const Rml::Event& event);
		void drag(const Rml::Event& event);
		void letGo();
		void change(size_t index, const engine::EqBand& to);
		void show();
		void showLabels();
		void showReadout(const Rml::Event* event); // where the mouse is, or null once it left
		// Where the mouse is, 0 to 1 from the left and from the bottom.
		Rml::Vector2<double> position(const Rml::Event& event);

		widgets::Listener m_listener{[this](Rml::Event& event) { listen(event); }};
		engine::ChannelSections m_sections;
		double m_sampleRate = 48000.0;
		bool m_shown = false;                    // m_sections is shown
		Curve* m_line = nullptr;                 // what sounds
		Curve* m_bypassedLine = nullptr;         // what a bypassed equalizer would do
		std::array<Rml::Element*, 4> m_points{}; // the bands', once they were on
		Rml::Element* m_readout = nullptr;       // once the mouse was over it
		std::optional<size_t> m_grabbed;         // the band that the mouse holds
		std::optional<engine::EqBand> m_held;    // the engine's settings for it since the mouse's last change
		Rml::Vector2<double> m_last;             // where the mouse was
		bool m_added = false;                    // the last press turned its band on
		bool m_addedBefore = false;              // the one before it did
		int m_gesture = 0;                       // of the press, 0 until it changes something
	};

	void registerEqDisplay(RmlUi& rmlui, const StringTable& strings);
}
