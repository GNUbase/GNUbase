// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/settings/store.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

// What the Mackie Control devices show and control (#194, docs/features/mackie-control.md): the channel set, the
// V-pots' assignment with its pages, and the feedback that draws them on the devices. mackiecontrol.cpp has the
// commands.
namespace gnubase::engine::midi::mackie
{
	inline constexpr size_t g_strips = 8;      // one device's channel strips; together the devices form one surface
	inline constexpr size_t g_maxDevices = 8;  // a main unit and its extenders
	inline constexpr int g_masterFader = -1;   // the master fader's key in Surface::written, a strip's is its number
	inline constexpr int g_faderRange = 16383; // the faders' 14-bit range
	inline constexpr double g_meterModeHold = 600.0; // ms: the device ignores its display after a meter mode change

	// The protocol's messages, on MIDI channel 0: the buttons as notes, which also switch their LEDs, the V-pots as
	// control changes 16 to 23 (48 to 55 are their LED rings, output only), the faders as pitch bends on the strip's
	// MIDI channel, the master fader's on channel 8. The master section's buttons have the names of the layout that the
	// reference describes (Remote Control Devices p. 7).
	enum Note : uint8_t
	{
		NoteRec = 0,       // + strip
		NoteSolo = 8,      // + strip
		NoteMute = 16,     // + strip
		NoteSelect = 24,   // + strip
		NoteVpotPush = 32, // + strip
		NoteFirst = 40,    // the ASSIGNMENT section: routing
		NoteLast = 41,     // sends
		NotePan = 42,
		NotePlugins = 43,
		NoteEq = 44,
		NoteDynamics = 45, // DYN/FX/AUX: the channel strip
		NoteBankLeft = 46,
		NoteBankRight = 47,
		NoteChannelLeft = 48, // the pages of the V-pots' assignment
		NoteChannelRight = 49,
		NoteFlip = 50,
		NoteEdit = 51,
		NoteNameValue = 52,
		NoteTimeFormat = 53, // SMPTE/BEATS
		NoteFunction = 54,   // + 0 to 7: F1 to F8
		NoteFaderBank = 62,  // + 0 to 7: the right FADER BANKS section's 1 to 8
		NoteUndo = 70,
		NoteRedo = 71,
		NoteSave = 72,
		NoteRevert = 73,
		NoteRead = 74,
		NoteWrite = 75,
		NoteSends = 76, // the effect channels' first inserts
		NoteProject = 77,
		NoteMixer = 78,
		NoteMotors = 79,
		NoteInstrument = 80,
		NoteMaster = 81,
		NoteSoloDefeat = 82,
		NoteShift = 83,
		NoteLeft = 84, // the locators
		NoteRight = 85,
		NoteCycle = 86,
		NotePunch = 87,
		NotePrevious = 88, // the markers
		NoteAdd = 89,
		NoteNext = 90,
		NoteRewind = 91,
		NoteFastForward = 92,
		NoteStop = 93,
		NotePlay = 94,
		NoteRecord = 95,
		NoteUp = 96, // the navigation buttons
		NoteDown = 97,
		NoteArrowLeft = 98,
		NoteArrowRight = 99,
		NoteZoom = 100,
		NoteScrub = 101,
		NoteFootSwitch = 102,  // + 0 or 1
		NoteFaderTouch = 104,  // + strip; the master fader's touch is note 112
		NoteTimecodeLed = 113, // output only, as those below
		NoteBeatsLed = 114,
		NoteSoloLed = 115, // RUDE SOLO
	};
	enum Controller : uint8_t
	{
		ControllerVpot = 16,     // + strip
		ControllerVpotRing = 48, // + strip, output only: the V-pot's LED ring
		ControllerWheel = 60,
		ControllerTime = 64, // + digit from the right, output only: the time display's ten digits
	};

	// What the V-pots are assigned to (Remote Control Devices pp. 15-45).
	enum class Mode : uint8_t
	{
		Routing,       // of the channel set's channels, as Pan and ChannelSends are
		Sends,         // the selected channel's sends
		ChannelSends,  // one send slot of the channel set's channels
		Pan,           // the standard panner
		Inserts,       // a selected insert effect of the selected channel
		QuickControls, // the selected track's
		Eq,            // the selected channel's equalizer on one page
		EqPages,       // the same on two pages
		Strip,         // the selected channel's gate, compressor and limiter
		EffectInserts, // the first insert effect of a selected effect channel
		Instrument,    // the selected channel's instrument
		Instruments,   // a selected one of all instruments
		MasterInserts, // a selected insert effect of the main mix
		CueSends,      // one cue send of the channel set's channels
	};
	const std::vector<std::string>& modeNames();

	struct HeldCommand
	{
		std::string button;
		double time = 0.0;
	};

	// A control that a held fader wrote with held, which its release lets go of: a channel's target, or a bus's
	// volume (the master fader's). The release finds it again when the strip shows another channel or parameter by
	// then, as a bank shift, SHIFT and a channel type, a mode or page change or FLIP makes it (p. 894).
	struct FaderWrite
	{
		ObjectId channel = 0; // the channel, 0 for the master fader's bus
		ObjectId bus = 0;
		AutomationTarget target;
	};
	inline bool operator==(const FaderWrite& a, const FaderWrite& b)
	{
		return a.channel == b.channel && a.bus == b.bus && a.target == b.target;
	}

	struct Device
	{
		int id = 0;
		std::string name;
		std::string input;
		std::string output;
		bool autoSelect = false;
		bool relayClick = false;
		int smartSwitchDelay = 0;      // ms, 0 for never
		Json commands = Json::array(); // the user commands: {button, target}
		// The message that the device last got on its output for each thing it shows, such as "fader:<strip>".
		std::map<std::string, std::vector<uint8_t>> sent;
		// User command buttons held now, for the smart switch: the command's button name and when it was pressed.
		std::map<int, HeldCommand> held;
		// The display text waits after a meter mode change: textHeld marks it, and the next refresh sets textHoldUntil
		// to its own now plus g_meterModeHold, in the time base of Surface::now.
		bool textHeld = false;
		double textHoldUntil = 0.0;
		int meterMode = -1; // the last meter mode bits sent, 1 or 5
	};

	struct Surface
	{
		explicit Surface(const std::filesystem::path& directory);

		settings::Store store;
		// In the order they were added; device i's strips are the surface's 8*i to 8*i+7, and the first one has the
		// master section.
		std::vector<Device> devices;
		int bank = 0;                   // the channel set's first channel, as a position among the shown channels
		ObjectId selected = 0;          // the selected channel's id, 0 for none, so that the surface follows it when
										// tracks are added, moved or removed around it
		std::optional<TrackType> shown; // the only channel type that the channel set shows, or none for all
		bool shift = false;             // the SHIFT button is held
		Mode mode = Mode::Pan;
		int page = 0;
		int item = 0;         // the send slot, insert slot, strip module or instrument the mode shows
		std::set<int> pushed; // Eq: the V-pots pushed to their second parameter
		// The faders that are held now (their touch messages, notes 104 to 111), by strip on the surface, and the
		// master fader's, whose touch is note 112: what they write is held while they are, and the release punches
		// the write pass out (p. 894).
		std::set<int> touched;
		bool masterTouched = false;
		// What each of them wrote with held, by strip on the surface, and the master fader's as g_masterFader: its
		// release lets go of these and of nothing else, so that a strip that shows another channel or parameter by
		// then doesn't punch out a pass that isn't its own (p. 894).
		std::map<int, std::vector<FaderWrite>> written;
		bool flip = false;            // the faders and the V-pots have switched their functions
		bool values = false;          // NAME/VALUE: the display shows the values instead of the names
		bool timecode = false;        // SMPTE/BEATS: the time display shows timecode
		bool soloListens = false;     // the SOLO buttons are listen buttons
		bool motors = true;           // the motor faders follow
		bool zoom = false;            // the navigation buttons zoom
		bool meters = false;          // SHIFT and SMPTE/BEATS: level meters in the displays
		bool jog = false;             // SCRUB: the jog wheel plays while it moves the cursor
		bool jogPlayback = false;     // the jog wheel started playback
		double jogUntil = 0.0;        // ms: playback stops after this when the wheel stands still
		int64_t jogPosition = 0;      // samples: where the wheel last put the cursor while it was moving
		int winding = 0;              // the REWIND (-1) or FAST FWD (1) button is held
		double woundAt = 0.0;         // ms: up to when the held button has wound
		double now = 0.0;             // ms: when the last input or refresh came
		std::map<int, double> edited; // the V-pots that were just moved: until when (ms) the display shows the value
		// The parameters that the current movement has changed, by channel and target, and when (ms) it last changed
		// one.
		std::set<std::pair<ObjectId, std::string>> moved;
		double movedAt = 0.0;

		size_t width() const { return g_strips * devices.size(); }
		void setMode(Mode to);
		// Lets go of the held buttons and of the held faders, whose device went away while they were held and so
		// never tells that they were released: a strip that nobody holds doesn't count as held, so that a jump
		// doesn't block its lane.
		void releaseButtons();
		// What the held faders wrote, which a caller lets go of when their device went away for good
		// (mackieControl.remove and mackieControl.set): the surface forgets it then, so that a touch or a release
		// that comes later lets go of nothing. A device that only lost its input port keeps it, and the next touch
		// or release of its strips lets go of it.
		std::vector<FaderWrite> takeWritten();
	};

	// The channels that the channel set moves over, in the track list's order: the tracks that have a channel, of the
	// shown type.
	std::vector<ObjectId> channelsOf(const Surface& surface, const Project& project);
	// The channel at a position among them, 0 for none.
	ObjectId channelAt(const Surface& surface, const Project& project, size_t position);

	// Where a parameter's value is on a fader or V-pot, 0 to 1, and back: volumes and send levels on the mixer's fader
	// scale, frequencies logarithmically, everything else linearly.
	class Scale
	{
	public:
		// described is a parameter as parameter.list describes it.
		explicit Scale(const Json& described);
		explicit Scale(const ControlledParameter& parameter);
		double position(double value) const;
		double value(double position) const;
		// The value clicks of a V-pot away: a click is a step of a stepped parameter, else 1/64 of the range.
		double turned(double from, double clicks) const;

	private:
		bool m_volume = false;
		bool m_logarithmic = false;
		double m_minimum = 0.0;
		double m_maximum = 1.0;
		double m_step = 0.0; // 0 for a continuous parameter
	};

	// What one V-pot controls in the current mode and page.
	enum class CueSetting : uint8_t
	{
		Level,
		On,
		PreFader,
		Pan,
		All,
	};

	// One of the places a channel's audio can go: its output, the bus it listens to, or one of its sends'
	// destinations.
	struct Destination
	{
		ObjectId id = 0; // 0 for none
		std::string name;
	};
	// Where a channel's sends can go (Remote Control Devices pp. 19-23): none, and the group, effect and folder
	// channels other than its own whose audio doesn't come back to it. reach is the channel's, from routingReach: the
	// one walk that answers it for all the sends of a page.
	std::vector<Destination> sendDestinationsOf(const Project& project, ObjectId channel, const RoutingReach& reach);
	// Where a channel plays (its output) or what it records or listens to (its input, pp. 28-29): none, the
	// top-level busses of that direction, and the group, effect and folder channels, without those its audio comes
	// back from.
	std::vector<Destination> routingChoicesOf(
		const Project& project, ObjectId channel, bool input, const RoutingReach& reach);

	struct Cell
	{
		enum class Kind : uint8_t
		{
			None,
			Parameter, // parameter of channel (or of a bus)
			Item,      // selects the mode's item
			Active,    // switches the plugin in slot on or off
			Monitor,   // switches the channel's monitoring
			AllSends,  // switches all sends of channel on or off
			CueSend,   // a cue send's level, switch, pre-fader, pan, or all of channel
			SendPan,   // a send's panning
			Choice,    // picks one of the places the channel's audio goes: a send's destination, its output or input
		};
		Kind kind = Kind::None;
		std::string text; // the parameter's short name, or what a cell without a parameter shows
		ObjectId channel = 0;
		ControlledParameter parameter;
		ObjectId slot = 0;
		bool on = false; // Active, Monitor, AllSends and the cue send's switches
		CueSetting cueSetting = CueSetting::Level;
		uint8_t cue = 0;    // the cue mix's slot, 1 to g_maxCueMixes (0 for All)
		double value = 0.0; // the cue send's level in dB or pan, or a send's pan
		uint8_t send = 0;   // SendPan and Choice: the send, 1 to g_maxSends, 0 for the channel's own routing
		bool input = false; // Choice: the channel's input bus instead of its output
		std::vector<Destination> choices; // Choice: where it can go, none first
		ObjectId choice = 0;              // Choice: where it goes now, which the choices may not have
	};
	struct Page
	{
		std::vector<Cell> cells; // one per V-pot of the surface
		std::string title;       // the mode, or the plugin shown
		std::string subtitle;    // what the page has, or the selected channel's name
		bool perChannel = false; // each V-pot belongs to the channel of its strip
		int pages = 1;
		int items = 1;
	};
	// The surface's page, which it holds at the last one, and its item too.
	Page pageOf(const ProjectModel& model, Surface& surface);

	// Sends a message to the device, if its output is there, and keeps it as what the device last got for key; or
	// forgets that when it didn't get it.
	void send(ProjectModel& model, Device& device, const std::string& key, const std::vector<uint8_t>& bytes);

	// Sends the main unit the digits of its time display that changed.
	void sendTime(ProjectModel& model, Surface& surface, CommandContext& context);
	// Whether the device's display text still waits after a meter mode change.
	bool displayTextHeld(const Device& device, const Surface& surface);
	// Each strip's meter level, and the SIGNAL LED, with the channels' levels as they are now.
	void sendMeters(ProjectModel& model, Surface& surface, CommandContext& context);
	// Sends each device what changed since it last got it: faders, LED rings, button LEDs, meter modes, meters and
	// displays.
	void sendFeedback(ProjectModel& model, Surface& surface, CommandContext& context);
}
