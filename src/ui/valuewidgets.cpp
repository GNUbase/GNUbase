// SPDX-License-Identifier: GPL-3.0-or-later
// The widgets with a number (ui/widgets.h): knobs, faders, sliders, value fields and meters.
#include "ui/widgets.h"

#include "engine/midi/chords.h"
#include "ui/enginebinding.h"
#include "ui/metercolors.h"
#include "ui/rmlui.h"
#include "ui/wheel.h"
#include "ui/widgetutils.h"

#include <RmlUi/Core/ComputedValues.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/Element.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlInput.h>
#include <RmlUi/Core/Event.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/Factory.h>
#include <RmlUi/Core/Geometry.h>
#include <RmlUi/Core/Input.h>
#include <RmlUi/Core/Mesh.h>
#include <RmlUi/Core/RenderManager.h>
#include <RmlUi/Core/StringUtilities.h>
#include <RmlUi/Core/SystemInterface.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace gnubase::ui
{
	namespace
	{
		using widgets::appendPart;
		using widgets::format;
		using widgets::number;
		using widgets::parse;
		using widgets::showText;

		// How far the mouse moves for the whole range of a knob or a value field, in dp.
		constexpr float g_dragRange = 200.0F;
		// Shift makes drags, wheel turns and arrow keys this much finer.
		constexpr float g_fine = 0.1F;
		// The level below which a step of a volume goes to silence, in dB.
		constexpr float g_lowestVolumeStep = -60.0F;
		// How long after the last wheel turn the control counts as let go, in seconds: a wheel has no release.
		constexpr double g_wheelRelease = 0.5;

		// What a ValueControl hears to change its value or to end a gesture.
		constexpr std::array<Rml::EventId, 6> g_gestureEvents = {Rml::EventId::Mousescroll, Rml::EventId::Mouseout,
			Rml::EventId::Mousedown, Rml::EventId::Mouseup, Rml::EventId::Dragend, Rml::EventId::Keyup};

		std::string percent(float fraction)
		{
			return format(fraction * 100.0F) + "%";
		}

		// A widget with a number: the attributes value, min (0), max (1), default (min) and step (a hundredth of the
		// range). Dragging changes the value, up or to the right for more, the wheel and the arrow keys by a step; all
		// of them ten times finer with Shift. Ctrl-click (Cmd-click on macOS) sets the default. Each change sets the
		// value attribute and sends a change event with the value as a float and the gesture it belongs to as an
		// integer: the changes of one drag, of wheel turns until the mouse leaves, of an arrow key until it is released
		// and a typed value have the same gesture, and the next gesture has a higher one, so that a document can make
		// each gesture one undo step (history.transaction's merge). The end of a gesture, and for the wheel a pause
		// after a turn, goes to the engine bindings (EngineBinding::gestureEnded) and as the event gestureend, with the
		// gesture, to the document, which let go of the control for the automation it writes (#2873); turns after the
		// pause take it again, still in the same gesture. During a drag it shows the drag's value: a value
		// set meanwhile, such as the engine's answer to an earlier step, shows when the drag ends, unless the drag
		// changed the value after it came (#716). With scale="volume" its travel is a volume fader's scale
		// (widgets::volumePosition), whose bottom is silence. The attributes unit and decimals (2) say how its value
		// reads; the units pan and ratio read L50, C and R50, and 4.0:1.
		class ValueControl : public Rml::Element, public widgets::NumberWidget
		{
		public:
			explicit ValueControl(const Rml::String& tag) : Rml::Element(tag)
			{
				for (const Rml::EventId id : g_gestureEvents)
					AddEventListener(id, &m_listener);
			}

			~ValueControl() override
			{
				for (const Rml::EventId id : g_gestureEvents)
					RemoveEventListener(id, &m_listener);
				if (m_taken) // it went in the middle of a gesture
					EngineBinding::gestureEnded(m_gesture);
			}

			ValueControl(const ValueControl&) = delete;
			ValueControl& operator=(const ValueControl&) = delete;
			ValueControl(ValueControl&&) = delete;
			ValueControl& operator=(ValueControl&&) = delete;

			// The events that the widget listens to rather than handling them as default actions: the wheel, which
			// has none, and those of its parts.
			virtual void listen(Rml::Event& event)
			{
				// What ends a gesture: a click, the end of a drag, the mouse leaving the widget outside a drag, a
				// released key.
				const Rml::EventId kind = event.GetId();
				if (kind == Rml::EventId::Mousedown || kind == Rml::EventId::Mouseup || kind == Rml::EventId::Dragend ||
					kind == Rml::EventId::Keyup ||
					(kind == Rml::EventId::Mouseout && event.GetTargetElement() == this && !m_dragging))
				{
					if (kind == Rml::EventId::Dragend)
						endDrag();
					endGesture();
					return;
				}
				if (kind != Rml::EventId::Mousescroll || !active())
					return;
				change(stepped(value(), -wheelLines(event) * step() * fineness(event)), true, true);
				event.StopPropagation(); // the wheel turns the widget, it doesn't scroll what's around it
			}

			void ProcessDefaultAction(Rml::Event& event) override
			{
				Rml::Element::ProcessDefaultAction(event);
				if (!active())
					return;
				switch (event.GetId())
				{
				case Rml::EventId::Mousedown:
					// The default may lie outside min and max: a send knob's is the default send level (#861).
					if (event.GetParameter("button", 0) == 0 &&
						(event.GetParameter("ctrl_key", false) || event.GetParameter("meta_key", false)))
						change(number(*this, "default", minimum()), false);
					break;
				case Rml::EventId::Dragstart:
					m_last = position(event);
					m_unrounded = value();
					m_dragging = true;
					m_dragged = format(value());
					break;
				case Rml::EventId::Drag:
				{
					const float at = position(event);
					const float pixels = std::max(travel(), 1.0F);
					// From where the drag would be without rounding: a document that rounds each change to a step
					// would otherwise hold back moves smaller than half a step (#691).
					m_unrounded = std::clamp(moved(m_unrounded, (at - m_last) / pixels, fineness(event)),
						std::min(minimum(), maximum()), std::max(minimum(), maximum()));
					change(m_unrounded);
					m_last = at;
					break;
				}
				case Rml::EventId::Keydown:
				{
					const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
					if (key == Rml::Input::KI_UP || key == Rml::Input::KI_RIGHT)
						change(stepped(value(), step() * fineness(event)));
					else if (key == Rml::Input::KI_DOWN || key == Rml::Input::KI_LEFT)
						change(stepped(value(), -step() * fineness(event)));
					else
						break;
					event.StopPropagation(); // the widget used the key: no key command runs for it
					break;
				}
				default:
					break;
				}
			}

			std::string readout() const override
			{
				return HasAttribute("unit") || HasAttribute("decimals") ? text(true) : std::string();
			}

			bool enter(const std::string& typed) override
			{
				const std::optional<float> to = read(typed);
				if (!to)
					return false;
				endGesture(); // a typed value is a gesture of its own
				change(*to);
				endGesture();
				return true;
			}

		protected:
			float minimum() const { return number(*this, "min", 0.0F); }
			float maximum() const { return number(*this, "max", 1.0F); }
			float step() const { return number(*this, "step", (maximum() - minimum()) / 100.0F); }
			// Shift makes a change finer.
			static float fineness(const Rml::Event& event)
			{
				return event.GetParameter("shift_key", false) ? g_fine : 1.0F;
			}
			float value() const
			{
				return std::clamp(number(*this, "value", number(*this, "default", minimum())),
					std::min(minimum(), maximum()), std::max(minimum(), maximum()));
			}

			bool volumeScale() const { return GetAttribute<Rml::String>("scale", "") == "volume"; }

			// The value as text, as the unit attribute says, with the unit or as a text field takes it.
			std::string text(bool withUnit) const
			{
				const auto unit = GetAttribute<Rml::String>("unit", "");
				const auto decimals = static_cast<int>(number(*this, "decimals", 2.0F));
				std::string shown;
				if (volumeScale() && value() <= widgets::g_silence)
				{
					shown = "-inf";
				}
				else if (unit == "note")
				{
					shown = engine::midi::pitchName(static_cast<int>(std::lround(value())));
				}
				else if (unit == "pan")
				{
					const float side = std::round((value() - panCenter()) * panPercent());
					if (side == 0.0F)
						return "C";
					return (side < 0.0F ? "L" : "R") + format(std::abs(side), 0);
				}
				else
				{
					shown = format(value(), decimals);
				}
				if (withUnit && !unit.empty() && unit != "note")
					shown += unit == "ratio" ? std::string(":1") : " " + unit;
				return shown;
			}

			// The value a typed text means, not yet within the range, or nothing.
			std::optional<float> read(const std::string& typed) const
			{
				const auto unit = GetAttribute<Rml::String>("unit", "");
				if (volumeScale() && typed.find("-inf") != std::string::npos)
					return widgets::g_silence;
				if (unit == "note")
				{
					if (const std::optional<float> number = parse(typed))
						return number;
					if (const std::optional<int> pitch = engine::midi::pitchFromName(typed))
						return static_cast<float>(*pitch);
					return std::nullopt;
				}
				if (unit != "pan")
					return parse(typed);
				float side = 1.0F;
				std::string digits;
				for (const char letter : typed)
				{
					if (letter == 'C' || letter == 'c')
						return panCenter();
					if (letter == 'L' || letter == 'l')
						side = -1.0F;
					else if (letter != 'R' && letter != 'r')
						digits += letter;
				}
				const std::optional<float> amount = parse(digits);
				return amount ? std::optional(panCenter() + (side * *amount / panPercent())) : std::nullopt;
			}

			// A pan goes from -1 to 1, or as a controller value from 0 to 127 with 64 in the center.
			float panCenter() const { return minimum() < 0.0F ? 0.0F : 64.0F; }
			float panPercent() const { return maximum() <= 1.0F ? 100.0F : 1.0F; }

			// A value moved by a fraction of the travel.
			float moved(float from, float by, float fine) const
			{
				if (volumeScale())
					return widgets::volumeAt(widgets::volumePosition(from, maximum()) + (by * fine), maximum());
				return from + (by * (maximum() - minimum()) * fine);
			}

			// A value a number of units on. A volume goes from -60 dB to silence and back in one step.
			float stepped(float from, float by) const
			{
				const float to = from + by;
				if (!volumeScale() || to >= g_lowestVolumeStep || by == 0.0F)
					return to;
				return by < 0.0F ? widgets::g_silence : g_lowestVolumeStep;
			}

			// Where the value is between min and max, 0 to 1.
			float fraction() const
			{
				if (volumeScale())
					return widgets::volumePosition(value(), maximum());
				const float range = maximum() - minimum();
				return range == 0.0F ? 0.0F : std::clamp((value() - minimum()) / range, 0.0F, 1.0F);
			}

			// Sets the value, within min and max unless within is false, and tells about it if it changed. A value
			// outside them shows at the nearer end, from where a drag, the wheel or a key changes it: a change within
			// them to that end isn't one. After a turn of the wheel, which has no release, the control is let go once
			// no other change follows, as the mouse may rest on it.
			void change(float to, bool within = true, bool wheel = false)
			{
				if (within)
					to = std::clamp(to, std::min(minimum(), maximum()), std::max(minimum(), maximum()));
				const float current =
					within ? value() : number(*this, "value", std::numeric_limits<float>::quiet_NaN());
				if (to == current && HasAttribute("value"))
					return;
				m_dragged = format(to);
				m_held.reset(); // what the mouse does now comes after it
				m_changing = true;
				SetAttribute("value", m_dragged);
				m_changing = false;
				if (!m_gesturing)
				{
					m_gesture = widgets::nextGesture();
					m_gesturing = true;
				}
				m_taken = true;
				m_turned.reset();
				if (wheel && !m_dragging)
				{
					m_turned = Rml::GetSystemInterface()->GetElapsedTime();
					if (GetContext() != nullptr)
						GetContext()->RequestNextUpdate(g_wheelRelease);
				}
				Rml::Dictionary parameters;
				parameters["value"] = to;
				parameters["gesture"] = m_gesture;
				// A value that the document sets in answer, such as the change rounded, is the drag's.
				const Rml::ObserverPtr<Rml::Element> alive = GetObserverPtr();
				m_changing = true;
				DispatchEvent(Rml::EventId::Change, parameters);
				if (alive)
					m_changing = false;
			}

			// The next change starts another gesture.
			void endGesture()
			{
				m_gesturing = false;
				letGo();
			}

			void OnUpdate() override
			{
				Rml::Element::OnUpdate();
				if (!m_turned)
					return;
				const double left = *m_turned + g_wheelRelease - Rml::GetSystemInterface()->GetElapsedTime();
				if (left <= 0.0)
					letGo(); // the gesture goes on: later turns are the same undo step
				else if (GetContext() != nullptr)
					GetContext()->RequestNextUpdate(left);
			}

			// Tells that the control isn't held any more.
			void letGo()
			{
				m_turned.reset();
				if (!std::exchange(m_taken, false))
					return;
				EngineBinding::gestureEnded(m_gesture);
				Rml::Dictionary parameters;
				parameters["gesture"] = m_gesture;
				DispatchEvent("gestureend", parameters);
			}

			// Whether the user can change it now.
			virtual bool active() const { return !HasAttribute("disabled"); }
			// Drags are vertical unless this says they're horizontal.
			virtual bool horizontal() const { return false; }
			// How many pixels the mouse moves for the whole range.
			virtual float travel() const
			{
				return g_dragRange * (GetContext() != nullptr ? GetContext()->GetDensityIndependentPixelRatio() : 1.0F);
			}
			// Shows the value: the position of a part, a text.
			virtual void show() = 0;

			void OnAttributeChange(const Rml::ElementAttributes& changed) override
			{
				Rml::Element::OnAttributeChange(changed);
				if (changed.count("disabled") != 0)
					SetPseudoClass("disabled", HasAttribute("disabled"));
				if (changed.count("value") != 0 && m_dragging && !m_changing)
				{
					// A value set during a drag, such as the engine's, which may be older than the drag's: the control
					// keeps the drag's until the drag ends (#716).
					m_held = GetAttribute<Rml::String>("value", "");
					m_changing = true;
					SetAttribute("value", m_dragged);
					m_changing = false;
					return; // shown
				}
				if (changed.count("value") != 0 && m_dragging)
					m_dragged = GetAttribute<Rml::String>("value", "");
				show();
			}

		private:
			// The drag ends with the value set during it, unless the drag changed the value after that.
			void endDrag()
			{
				m_dragging = false;
				if (std::optional<std::string> held = std::exchange(m_held, std::nullopt))
					SetAttribute("value", *held);
			}

			float position(const Rml::Event& event) const
			{
				return horizontal() ? event.GetParameter("mouse_x", 0.0F) : -event.GetParameter("mouse_y", 0.0F);
			}

			float m_last = 0.0F;               // where the mouse was in the drag
			float m_unrounded = 0.0F;          // the drag's value before the document rounded it
			bool m_dragging = false;           // from dragstart to dragend
			std::string m_dragged;             // the value the drag gave it
			std::optional<std::string> m_held; // a value set during the drag, after its last change
			bool m_changing = false;           // it sets its value itself
			int m_gesture = 0;                 // the gesture of the last change
			bool m_gesturing = false;          // the next change belongs to it
			bool m_taken = false;              // the gesture holds the control
			std::optional<double> m_turned;    // when the wheel last turned it, until it is let go

		protected:
			widgets::Listener m_listener{[this](Rml::Event& event) { listen(event); }};
		};

		// What a value control or a text display hears from its text field: change tells that the user typed.
		constexpr std::array<Rml::EventId, 3> g_inputEvents = {
			Rml::EventId::Blur, Rml::EventId::Keydown, Rml::EventId::Change};

		// Whether a change of the text field is typing, rather than the line break that Enter sends without changing
		// the text.
		bool typed(const Rml::Event& change)
		{
			return !change.GetParameter("linebreak", false);
		}

		// A value control that a double click edits as text, in a text field over it, with the state class .editing:
		// Enter or leaving the field takes the value typed, Escape keeps the value, and so does a field nothing was
		// typed into, so that a value with more decimals than it shows isn't rounded to them.
		class EditedControl : public ValueControl
		{
		public:
			using ValueControl::ValueControl;

			~EditedControl() override
			{
				if (m_input != nullptr)
					for (const Rml::EventId id : g_inputEvents)
						m_input->RemoveEventListener(id, &m_listener);
			}

			EditedControl(const EditedControl&) = delete;
			EditedControl& operator=(const EditedControl&) = delete;
			EditedControl(EditedControl&&) = delete;
			EditedControl& operator=(EditedControl&&) = delete;

			void listen(Rml::Event& event) override
			{
				if (m_input == nullptr || event.GetTargetElement() != m_input)
				{
					ValueControl::listen(event);
					return;
				}
				switch (event.GetId())
				{
				case Rml::EventId::Blur:
					finishEditing(true);
					break;
				case Rml::EventId::Change:
					m_typed = m_typed || typed(event);
					break;
				case Rml::EventId::Keydown:
				{
					// Before the text field, which keeps Enter to itself.
					const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
					if (key == Rml::Input::KI_RETURN || key == Rml::Input::KI_NUMPADENTER ||
						key == Rml::Input::KI_ESCAPE)
					{
						finishEditing(key != Rml::Input::KI_ESCAPE);
						event.StopPropagation();
					}
					break;
				}
				default:
					break;
				}
			}

			void ProcessDefaultAction(Rml::Event& event) override
			{
				ValueControl::ProcessDefaultAction(event);
				// Dblclick comes with the second press, which may start a drag, as right after a Ctrl-click: editing
				// starts once it is let go without one. Its propagation goes on, or RmlUi starts no drag.
				if (event == Rml::EventId::Dblclick && active())
				{
					m_doubleClicked = !event.GetParameter("ctrl_key", false) && !event.GetParameter("meta_key", false);
				}
				else if (event == Rml::EventId::Dragstart)
				{
					m_doubleClicked = false;
				}
				else if (event == Rml::EventId::Click && std::exchange(m_doubleClicked, false) && active())
				{
					startEditing();
				}
			}

		protected:
			bool active() const override { return ValueControl::active() && !m_editing; }

			void addInput()
			{
				Rml::XMLAttributes attributes;
				attributes["type"] = "text";
				m_input = rmlui_dynamic_cast<Rml::ElementFormControlInput*>(
					AppendChild(Rml::Factory::InstanceElement(this, "input", "input", attributes)));
				for (const Rml::EventId id : g_inputEvents)
					m_input->AddEventListener(id, &m_listener);
			}

			void startEditing()
			{
				if (m_input == nullptr) // only once it is edited: a mixer has hundreds of knobs
					addInput();
				m_editing = true;
				SetClass("editing", true);
				showInput();
				m_input->Focus(true);
				m_input->Select();
			}

			// The text field shows the value.
			void showInput()
			{
				m_input->SetValue(text(false));
				m_typed = false; // after SetValue, whose text the text field may clean up with a change
			}

			void finishEditing(bool take)
			{
				if (!m_editing)
					return;
				m_editing = false;
				SetClass("editing", false);
				if (take && m_typed)
					enter(m_input->GetValue());
				if (GetContext() != nullptr && GetContext()->GetFocusElement() == m_input)
					m_input->Blur(); // the control keeps the focus
			}

			Rml::ElementFormControlInput* m_input = nullptr;
			bool m_editing = false;
			bool m_typed = false;         // the user typed while editing, even if the text is the same again
			bool m_doubleClicked = false; // the second press of a double click is held
		};

		// <knob-arc>: a knob's value as an arc in its color over the ring that the themes' skin draws around the dial
		// (knob-base.svg, #3365), from one position of the pointer to another, each from 0 to 1.
		class KnobArc final : public Rml::Element
		{
		public:
			using Rml::Element::Element;

			void set(float from, float to)
			{
				if (from == m_from && to == m_to)
					return;
				m_from = from;
				m_to = to;
				m_dirty = true;
			}

		protected:
			void OnPropertyChange(const Rml::PropertyIdSet& changed) override
			{
				Rml::Element::OnPropertyChange(changed);
				m_dirty = true; // the color or the opacity
			}

			void OnRender() override
			{
				const float size = GetBox().GetSize(Rml::BoxArea::Content).x;
				if (m_dirty || size != m_size)
				{
					m_size = size;
					m_dirty = false;
					m_geometry = GetRenderManager()->MakeGeometry(build(size));
				}
				m_geometry.Render(GetAbsoluteOffset(Rml::BoxArea::Content).Round());
			}

		private:
			Rml::Mesh build(float size) const
			{
				Rml::Mesh mesh;
				const float least = std::min(m_from, m_to);
				const float most = std::max(m_from, m_to);
				if (most - least < 0.005F || size <= 0.0F)
					return mesh;
				const Rml::ComputedValues& values = GetComputedValues();
				const Rml::ColourbPremultiplied colour = values.color().ToPremultiplied(values.opacity());
				// The skin's ring: 3 of 40 dp wide, its middle 17.5 from the centre. Its edges fade out over a pixel,
				// as the renderer smooths none.
				const float middle = size * 17.5F / 40.0F;
				const float half = std::max(size * 1.5F / 40.0F, 0.75F);
				const std::array<std::pair<float, Rml::ColourbPremultiplied>, 4> rings{
					std::pair{middle + half + 0.5F, Rml::ColourbPremultiplied(0, 0)}, {middle + half - 0.5F, colour},
					{middle - half + 0.5F, colour}, {middle - half - 0.5F, Rml::ColourbPremultiplied(0, 0)}};
				const int steps = std::max(2, static_cast<int>(std::ceil((most - least) * 48.0F)));
				for (int step = 0; step <= steps; ++step)
				{
					const float at = least + ((most - least) * static_cast<float>(step) / static_cast<float>(steps));
					const float angle = ((at * 270.0F) - 225.0F) * 3.14159265F / 180.0F;
					const Rml::Vector2f direction{std::cos(angle), std::sin(angle)};
					for (const auto& [radius, shade] : rings)
						mesh.vertices.push_back(
							{Rml::Vector2f{size / 2.0F, size / 2.0F} + (direction * radius), shade, {}});
				}
				for (int step = 0; step < steps; ++step)
					for (int ring = 0; ring < 3; ++ring)
					{
						const int a = (step * 4) + ring;
						mesh.indices.insert(mesh.indices.end(), {a, a + 4, a + 5, a, a + 5, a + 1});
					}
				return mesh;
			}

			float m_from = 0.0F;
			float m_to = 0.0F;
			float m_size = 0.0F;
			bool m_dirty = true;
			Rml::Geometry m_geometry;
		};

		// <knob>: a rotary control whose pointer turns from -135 to 135 degrees, dragged up and down.
		class Knob final : public EditedControl
		{
		public:
			explicit Knob(const Rml::String& tag) : EditedControl(tag)
			{
				appendPart(*this, "knob");
				m_arc = dynamic_cast<KnobArc*>(
					AppendChild(Rml::Factory::InstanceElement(this, "knob-arc", "knob-arc", Rml::XMLAttributes())));
				m_pointer = appendPart(*this, "knob-pointer");
				show();
			}

		protected:
			void show() override
			{
				if (m_pointer != nullptr)
					m_pointer->SetProperty("transform", "rotate(" + format((fraction() * 270.0F) - 135.0F) + "deg)");
				if (m_arc != nullptr)
					m_arc->set(origin(), fraction());
			}

		private:
			// Where the arc starts: a pan's at its default, also on MIDI's scale of 0 to 127, another at 0 on a scale
			// with a middle, such as a gain's, else at the least value.
			float origin() const
			{
				if (GetAttribute<Rml::String>("unit", "") == "pan" && maximum() > minimum())
					return std::clamp(
						(number(*this, "default", 0.0F) - minimum()) / (maximum() - minimum()), 0.0F, 1.0F);
				const bool middle = minimum() < 0.0F && maximum() > 0.0F && !volumeScale();
				return middle ? -minimum() / (maximum() - minimum()) : 0.0F;
			}

			KnobArc* m_arc = nullptr;
			Rml::Element* m_pointer = nullptr;
		};

		// <fader>: a vertical fader whose cap follows the mouse.
		class Fader final : public ValueControl
		{
		public:
			explicit Fader(const Rml::String& tag) : ValueControl(tag)
			{
				appendPart(*this, "fader");
				m_travel = appendPart(*this, "fader-travel");
				m_cap = appendPart(*m_travel, "fader-cap");
				show();
			}

		protected:
			float travel() const override { return m_travel->GetClientHeight(); }

			void show() override
			{
				if (m_cap != nullptr)
					m_cap->SetProperty("top", percent(1.0F - fraction()));
			}

		private:
			Rml::Element* m_travel = nullptr; // where the cap's centre goes
			Rml::Element* m_cap = nullptr;
		};

		// <slider>: a horizontal slider whose thumb follows the mouse, with the track filled up to it.
		class Slider final : public ValueControl
		{
		public:
			explicit Slider(const Rml::String& tag) : ValueControl(tag)
			{
				m_fill = appendPart(*appendPart(*this, "slider-track"), "slider-fill");
				m_travel = appendPart(*this, "slider-travel");
				m_thumb = appendPart(*m_travel, "slider-thumb");
				show();
			}

		protected:
			bool horizontal() const override { return true; }
			float travel() const override { return m_travel->GetClientWidth(); }

			void show() override
			{
				if (m_thumb == nullptr)
					return;
				m_fill->SetProperty("width", percent(fraction()));
				m_thumb->SetProperty("left", percent(fraction()));
			}

		private:
			Rml::Element* m_fill = nullptr;
			Rml::Element* m_travel = nullptr; // where the thumb's centre goes
			Rml::Element* m_thumb = nullptr;
		};

		// Starts editing the value field with autofocus that its document focused as it showed, at once rather than in
		// the next update: ElementDocument::Show sends show once it has set the focus. Then the field's text field has
		// the focus, and SDL's text input is on, for the keys typed next, whose text SDL makes only while it is (#548).
		// Stateless, for every document; it leaves a document once it has shown.
		class ShowListener final : public Rml::EventListener
		{
		public:
			void ProcessEvent(Rml::Event& event) override;
		};

		ShowListener g_showListener; // only on the UI thread

		// <valuefield>: the value as text, with the decimals (2) and the unit that its attributes give. Besides
		// dragging, a double click, or Enter while it has the focus, edits it as text (EditedControl). With autofocus,
		// it is edited, all of it selected so that the number typed replaces it, whenever it gets a visible focus: when
		// its document shows it focused, at once, or Tab moves to it, but not on a click.
		class ValueField final : public EditedControl
		{
		public:
			explicit ValueField(const Rml::String& tag) : EditedControl(tag)
			{
				m_text = appendPart(*this, "valuefield-text");
				addInput();
				show();
			}

			std::string readout() const override { return {}; } // it shows its value

			void listen(Rml::Event& event) override
			{
				if (m_editing && HasAttribute("autofocus") && stepEdited(event))
					return;
				EditedControl::listen(event);
			}

			void ProcessDefaultAction(Rml::Event& event) override
			{
				// A key before the update after Tab moved to it starts editing too, so that text handed to the context
				// after that keydown goes into the text field. A real keyboard's keydown right after Tab has no text:
				// SDL's text input is still off then, as the field itself, not its text field, had the focus.
				if (event == Rml::EventId::Keydown && m_focused)
					startFocused();
				EditedControl::ProcessDefaultAction(event);
				const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
				if (event == Rml::EventId::Keydown && active() &&
					(key == Rml::Input::KI_RETURN || key == Rml::Input::KI_NUMPADENTER))
				{
					event.StopPropagation(); // Enter edits the field, it doesn't click what's around it
					startEditing();
				}
				else if (event == Rml::EventId::Focus && event.GetTargetElement() == this &&
					HasAttribute("autofocus") && event.GetParameter("focus_visible", false))
				{
					m_focused = true;
					if (Rml::ElementDocument* document = GetOwnerDocument())
						document->AddEventListener(Rml::EventId::Show, &g_showListener);
				}
			}

			// Its document showed: if it has the focus that a visible focus gave it, editing starts.
			void shown()
			{
				if (m_focused)
					startFocused();
			}

		protected:
			// Editing starts on the update after the focus event, whose focus change is still under way, unless the
			// document showing started it.
			void OnUpdate() override
			{
				EditedControl::OnUpdate();
				if (m_focused)
					startFocused();
			}

			void show() override
			{
				if (m_text != nullptr)
					m_text->SetInnerRML(Rml::StringUtilities::EncodeRml(text(true)));
			}

		private:
			// Starts editing after a visible focus, if the field still has it.
			void startFocused()
			{
				m_focused = false;
				if (GetContext() != nullptr && GetContext()->GetFocusElement() == this && active())
					startEditing();
			}

			// While it is edited with autofocus, as it opens, the wheel and Up and Down still step it, from the number
			// typed if there is one, and the text field shows the new number, all of it selected (#548). A released key
			// ends the gesture.
			bool stepEdited(Rml::Event& event)
			{
				if (event == Rml::EventId::Keyup)
					endGesture();
				const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
				const bool arrow =
					event == Rml::EventId::Keydown && (key == Rml::Input::KI_UP || key == Rml::Input::KI_DOWN);
				if (!arrow && event.GetId() != Rml::EventId::Mousescroll)
					return false;
				float steps = -wheelLines(event);
				if (arrow)
					steps = key == Rml::Input::KI_UP ? 1.0F : -1.0F;
				const std::optional<float> typed = m_typed ? read(m_input->GetValue()) : std::nullopt;
				change(stepped(typed.value_or(value()), steps * step() * fineness(event)), true, !arrow);
				showInput();
				m_input->Select();
				// The field used it: the text field's own listener doesn't move the caret, nothing around it scrolls.
				event.StopImmediatePropagation();
				return true;
			}

			Rml::Element* m_text = nullptr;
			bool m_focused = false; // it has autofocus and got a visible focus, and editing hasn't started yet
		};

		void ShowListener::ProcessEvent(Rml::Event& event)
		{
			Rml::Element* document = event.GetCurrentElement();
			document->RemoveEventListener(Rml::EventId::Show, this);
			if (Rml::Context* context = document->GetContext())
				if (auto* field = dynamic_cast<ValueField*>(context->GetFocusElement()))
					field->shown();
		}

		// <textdisplay>: its value attribute as text, drawn like a display, such as a position in a time format. A
		// double click edits it as text, with the state class .editing: Enter, or leaving the field, sends change with
		// the text typed as value (a string), for the document to read and set, if anything was typed, even the text it
		// started with (the display may round, or have moved on, such as a position during playback); Escape keeps the
		// value.
		class TextDisplay final : public Rml::Element
		{
		public:
			explicit TextDisplay(const Rml::String& tag) : Rml::Element(tag)
			{
				m_text = appendPart(*this, "textdisplay-text");
				Rml::XMLAttributes attributes;
				attributes["type"] = "text";
				m_input = rmlui_dynamic_cast<Rml::ElementFormControlInput*>(
					AppendChild(Rml::Factory::InstanceElement(this, "input", "input", attributes)));
				for (const Rml::EventId id : g_inputEvents)
					m_input->AddEventListener(id, &m_listener);
				show();
			}

			~TextDisplay() override
			{
				for (const Rml::EventId id : g_inputEvents)
					m_input->RemoveEventListener(id, &m_listener);
			}

			TextDisplay(const TextDisplay&) = delete;
			TextDisplay& operator=(const TextDisplay&) = delete;
			TextDisplay(TextDisplay&&) = delete;
			TextDisplay& operator=(TextDisplay&&) = delete;

			void ProcessDefaultAction(Rml::Event& event) override
			{
				Rml::Element::ProcessDefaultAction(event);
				if (event == Rml::EventId::Dblclick && !m_editing && !HasAttribute("disabled"))
				{
					m_editing = true;
					SetClass("editing", true);
					m_input->SetValue(GetAttribute<Rml::String>("value", ""));
					m_typed = false; // after SetValue, whose text the text field may clean up with a change
					m_input->Focus(true);
					m_input->Select();
				}
			}

		protected:
			void OnAttributeChange(const Rml::ElementAttributes& changed) override
			{
				Rml::Element::OnAttributeChange(changed);
				if (changed.count("value") != 0)
					show();
			}

		private:
			void listen(Rml::Event& event)
			{
				if (event == Rml::EventId::Blur)
				{
					finishEditing(true);
					return;
				}
				if (event == Rml::EventId::Change)
				{
					m_typed = m_typed || typed(event);
					return;
				}
				// Before the text field, which keeps Enter to itself.
				const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
				if (key == Rml::Input::KI_RETURN || key == Rml::Input::KI_NUMPADENTER || key == Rml::Input::KI_ESCAPE)
				{
					finishEditing(key != Rml::Input::KI_ESCAPE);
					event.StopPropagation();
				}
			}

			void show()
			{
				if (m_text != nullptr)
					showText(*m_text, GetAttribute<Rml::String>("value", ""));
			}

			void finishEditing(bool take)
			{
				if (!m_editing)
					return;
				m_editing = false;
				SetClass("editing", false);
				if (GetContext() != nullptr && GetContext()->GetFocusElement() == m_input)
					m_input->Blur(); // the field keeps the focus
				// Text typed that is empty replaces the selected text without a change event from the text field
				// (#3381): a field whose text differs from the value it shows is taken too.
				const bool changed = m_input->GetValue() != GetAttribute<Rml::String>("value", "");
				if (take && (m_typed || changed))
				{
					Rml::Dictionary parameters;
					parameters["value"] = m_input->GetValue();
					DispatchEvent(Rml::EventId::Change, parameters);
				}
			}

			widgets::Listener m_listener{[this](Rml::Event& event) { listen(event); }};
			Rml::Element* m_text = nullptr;
			Rml::ElementFormControlInput* m_input = nullptr;
			bool m_editing = false;
			bool m_typed = false; // the user typed while editing, even if the text is the same again
		};

		// <meter>: a level meter, value and peak in dB between min (-60) and max (6), and an optional rms, the RMS
		// level. The level shows the lower part of the theme's meter fill, and the peak sits at its height; the RMS
		// level shows the fill again over it, up to its height (the style sheets tell them apart by [rms]). With the
		// scale's color handles (handles, ui/metercolors.h), the bar is solid slices in their colors instead. Engine
		// meters arrive once a frame (#111).
		class Meter final : public Rml::Element
		{
		public:
			explicit Meter(const Rml::String& tag) : Rml::Element(tag)
			{
				appendPart(*this, "meter");
				m_level = appendPart(*this, "meter-level");
				appendPart(*m_level, "meter-fill");
				m_rms = appendPart(*this, "meter-rms");
				appendPart(*m_rms, "meter-fill");
				m_peak = appendPart(*this, "meter-peak");
				show();
			}

		protected:
			void OnAttributeChange(const Rml::ElementAttributes& changed) override
			{
				Rml::Element::OnAttributeChange(changed);
				show();
			}

		private:
			float fraction(const std::string& attribute) const
			{
				const float minimum = number(*this, "min", -60.0F);
				const float range = number(*this, "max", 6.0F) - minimum;
				const float level = number(*this, attribute, minimum);
				return range <= 0.0F ? 0.0F : std::clamp((level - minimum) / range, 0.0F, 1.0F);
			}

			void show()
			{
				if (m_peak == nullptr)
					return;
				showColors();
				place(*m_level, fraction("value"));
				place(*m_rms, fraction("rms"));
				m_peak->SetProperty("bottom", percent(fraction("peak")));
			}

			// Moves a bar's top edge to its level. The bar is as tall as the meter, which crops what hangs out below:
			// a height of its own would have RmlUi lay out the whole document for every new level (#3177). The fill,
			// and the slices of the color handles, stay where the meter is, so that the level crops them rather than
			// squeezing them.
			static void place(Rml::Element& bar, float fraction)
			{
				bar.SetProperty("top", percent(1.0F - fraction));
				for (int i = 0; i < bar.GetNumChildren(); ++i)
					bar.GetChild(i)->SetProperty("top", percent(fraction - 1.0F));
			}

			// The bar's slices, when the handles or the scale changed: a slice per decibel and bar would cost much to
			// draw again for every level, and the level only crops them.
			void showColors()
			{
				const auto handles = GetAttribute<Rml::String>("handles", "");
				const float minimum = number(*this, "min", -60.0F);
				const float maximum = number(*this, "max", 6.0F);
				if (static_cast<std::string>(handles) == m_handles && minimum == m_minimum && maximum == m_maximum)
					return;
				m_handles = handles;
				m_minimum = minimum;
				m_maximum = maximum;
				drawMeterColors(*this, meterHandlesFromText(m_handles));
			}

			Rml::Element* m_level = nullptr;
			Rml::Element* m_rms = nullptr;
			Rml::Element* m_peak = nullptr;
			std::string m_handles;    // the handles the slices were drawn for
			float m_minimum = -60.0F; // the scale the slices were drawn for
			float m_maximum = 6.0F;
		};
	}

	void registerValueWidgets(RmlUi& rmlui)
	{
		rmlui.registerElement<KnobArc>("knob-arc");
		rmlui.registerElement<Knob>("knob");
		rmlui.registerElement<Fader>("fader");
		rmlui.registerElement<Slider>("slider");
		rmlui.registerElement<ValueField>("valuefield");
		rmlui.registerElement<Meter>("meter");
		rmlui.registerElement<TextDisplay>("textdisplay");
	}
}
