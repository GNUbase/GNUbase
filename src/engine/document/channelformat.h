// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Channel formats (#269): which speaker each audio channel of a bus or mixer channel feeds, and how audio converts
// from one format to another where a channel feeds a destination of a different format.
namespace gnubase::engine
{
	// The most audio channels a format has: fourth-order Ambisonics'.
	inline constexpr size_t g_maxFormatSpeakers = 25;

	enum class Speaker : uint8_t
	{
		M,   // mono
		L,   // front left
		R,   // front right
		C,   // front center
		Lfe, // low-frequency effects
		Ls,  // surround left (behind the listener)
		Rs,  // surround right
		Cs,  // surround center
		Sl,  // side left
		Sr,  // side right
		Tfl, // top front left
		Tfr, // top front right
		Tbl, // top back left
		Tbr, // top back right
		Tsl, // top side left
		Tsr, // top side right
		// The components of Ambisonics (AmbiX: ACN order, SN3D), up to the fourth order.
		Acn0,
		Acn1,
		Acn2,
		Acn3,
		Acn4,
		Acn5,
		Acn6,
		Acn7,
		Acn8,
		Acn9,
		Acn10,
		Acn11,
		Acn12,
		Acn13,
		Acn14,
		Acn15,
		Acn16,
		Acn17,
		Acn18,
		Acn19,
		Acn20,
		Acn21,
		Acn22,
		Acn23,
		Acn24,
	};

	// A speaker arrangement with a fixed speaker order, Microsoft's (front, then LFE, surround, side and top
	// channels): 5.1 is L R C LFE Ls Rs. None is a MIDI channel's: no audio.
	enum class ChannelFormat : uint8_t
	{
		None,
		Mono,
		Stereo,
		Lrc,       // L R C
		Lrs,       // L R Cs
		LrcLfe,    // L R C LFE
		LrsLfe,    // L R LFE Cs
		Lrcs,      // L R C Cs
		LrcsLfe,   // L R C LFE Cs
		Quadro,    // L R Ls Rs
		QuadroLfe, // L R LFE Ls Rs
		Surround50,
		Surround51,
		Cine60,  // L R C Ls Rs Cs
		Music60, // L R Ls Rs Sl Sr
		Surround70,
		Surround71, // L R C LFE Ls Rs Sl Sr
		// 3D: the 2D format with two (Tsl Tsr) or four (Tfl Tfr Tbl Tbr) top channels.
		Surround502,
		Surround512,
		Surround504,
		Surround514,
		Surround702,
		Surround712,
		Surround704,
		Surround714,
		Ambisonics1, // 4 components
		Ambisonics2, // 9
		Ambisonics3, // 16
		Ambisonics4, // 25
	};

	// The names commands and project files use: "mono", "stereo", "LRC", ..., "5.1", "7.1.4", "1OA";
	// MIDI channels' "none".
	const char* formatName(ChannelFormat format);
	std::optional<ChannelFormat> formatFromName(const std::string& name);
	std::vector<std::string> formatNames(); // every format with audio, for schemas

	// How many Speaker values there are; a channel's speaker states (#188) index by them.
	inline constexpr size_t g_speakerCount = static_cast<size_t>(Speaker::Acn24) + 1;

	const std::vector<Speaker>& speakers(ChannelFormat format);
	const char* speakerName(Speaker speaker); // "L", "LFE", "Ls" and so on
	// The speaker a command's speaker name names, or none for an unknown name.
	std::optional<Speaker> speakerFromName(const std::string& name);
	int channelCount(ChannelFormat format);
	// 1 to 4 for the Ambisonics formats, 0 for the others.
	int ambisonicsOrder(ChannelFormat format);

	// The format for a number of audio channels: mono, stereo, LRC, quadro, 5.0, 5.1, 7.0 and 7.1; None for any
	// other number.
	ChannelFormat defaultFormat(int channels);

	// The most audio channels defaultFormat knows a format for; the 3D and Ambisonics formats are chosen by name.
	inline constexpr int g_maxFormatChannels = 8;

	// What a channel of a file with channels channels is called when the file is split into mono files: its speaker
	// in defaultFormat(channels), or its number from 1 beyond g_maxFormatChannels.
	std::string splitChannelName(int channels, int channel);

	// What goes between a file's name and its channel's when the file is split into mono files, by nameFormat
	// (#477, the dialogs' Name Format): dash "-", underscore "_", dot "." or space " ".
	std::string splitSeparator(const std::string& nameFormat);

	// The gain of each source channel in each destination channel, gains[to * channelCount(from) + from], for audio
	// that a channel in the format from sends to a destination in the format to. Speakers that both formats have
	// connect one to one. The others fold into the destination's speakers by the reference's downmix tables, chained
	// where a format is further away: top side channels into the side channel below them at -1.5 dB (7.1.2 to 7.1, p.
	// 836), top front and back ones into the top side channel at -3.01 dB, side channels into the front and surround
	// channels on their side at -3.01 dB (7.1 to 5.1), center and LFE into L and R at -3.01 dB and surround channels
	// into the front channel on their side at -6.02 dB (5.1 to stereo); a surround center splits into Ls and Rs at
	// -3.01 dB, and Ls and Rs merge into it at -3.01 dB. L and R merge into mono at -3.01 dB each, and mono goes to C,
	// or to L and R at centerGain where there is no C, the gain of the pan law at the center. Ambisonics is encoded and
	// decoded (ambisonicsGains). Same formats give the identity; None gives no gains.
	std::vector<float> conversionGains(ChannelFormat from, ChannelFormat to, double centerGain);

	// The project's stereo pan law: how much a mono signal panned to the center is turned down on each side, so it
	// doesn't sound louder there than panned to one side. The side panned toward is at 0 dB with every law.
	enum class PanLaw : uint8_t
	{
		Off,          // "0dB": the center isn't turned down; the side panned away from goes down in a straight line
		Minus3,       // "-3dB", the default
		Minus4Point5, // "-4.5dB"
		Minus6,       // "-6dB"
		EqualPower,   // "equalPower": the power of both sides together stays the same, -3.01 dB at the center
	};

	const char* panLawName(PanLaw law);
	std::optional<PanLaw> panLawFromName(const std::string& name);
	std::vector<std::string> panLawNames();

	// The gains of the left and right side for a mono signal at pan, from -1 (left) to 1 (right). Equal power gives
	// the sine of (1 - pan) pi / 4 on the left and of (1 + pan) pi / 4 on the right; -3, -4.5 and -6 dB raise them
	// to the power that turns the center down by exactly that much.
	std::pair<double, double> panGains(PanLaw law, double pan);

	// The panner a channel gets from its format and its destination's. Mono and stereo channels on a stereo
	// destination pan, and a stereo channel's balance still applies on a mono one; on wider and Ambisonics destinations
	// they have the surround panner (surroundpan.h). Wider channels have none: they are converted.
	enum class Panner : uint8_t
	{
		None,
		Mono,     // a mono channel panned onto a stereo destination: its output is stereo
		Stereo,   // the balance or the combined panner of a stereo channel
		Surround, // the surround panner of a mono or stereo channel: its output has the destination's format
		Decoder,  // the Ambisonics decoder of an Ambisonics channel on a speaker destination: its output has its format
		Converter, // the format converter of a wider channel on a narrower destination: its output has the
				   // destination's format (reference manual p. 835, #188)
	};

	Panner pannerFor(ChannelFormat channel, ChannelFormat destination);
	// A send's panner: as pannerFor, but None instead of Decoder and Converter, as a send's audio is converted where
	// it sums into the destination. Mono and stereo sends into a wider destination have the surround panner. A cue
	// send takes the converter of its own where the channel is wider than its cue mix (p. 831), as pannerFor gives it.
	Panner sendPannerFor(ChannelFormat channel, ChannelFormat destination);
	// What a channel with the panner outputs if it is wider than the channel: stereo for Mono, the destination's format
	// for Surround, Decoder and Converter, else None.
	ChannelFormat pannerOutput(Panner panner, ChannelFormat destination);

	// Whether a channel of the format from reaches one of the format to through the format converter (#188): it has
	// more channels than the destination, and neither is Ambisonics, which decodes instead. A stereo channel into a
	// mono destination keeps its panner (reference manual p. 831), as do mono and stereo channels on wider ones.
	bool formatConverterNeeded(ChannelFormat from, ChannelFormat to) noexcept;

	// The panner a channel's user picked (reference manual pp. 831-833): the one its routing gives it (pannerFor), the
	// default, or the format converter, where the converter is the alternative to that panner.
	enum class ChannelPanner : uint8_t
	{
		Panner,    // the panner the routing gives: the standard one, the surround panner or the decoder
		Converter, // the format converter (pp. 831-836)
	};

	const char* channelPannerName(ChannelPanner panner) noexcept;
	std::optional<ChannelPanner> channelPannerFromName(const std::string& name) noexcept;

	// Whether a channel of the format from may take the converter instead of its panner (pp. 832-833): its format and
	// the destination's have other speakers, neither of them Ambisonics, and at least one of them is wider than
	// stereo, so that mono and stereo have their panners alone (p. 831).
	bool converterPannerApplies(ChannelFormat from, ChannelFormat to) noexcept;

	// Whether the Channel Panner submenu offers a choice for a channel of the format from into a destination of the
	// format to (pp. 832-833): the routing gives it a panner of its own (a mono or stereo channel into a wider
	// destination) and the converter applies.
	bool channelPannerChoosable(ChannelFormat from, ChannelFormat to) noexcept;

	// The panner a channel of the format from into a destination of the format to plays: the chosen converter where it
	// applies, else what the routing gives (pannerFor). A choice that doesn't apply to a destination stays for the
	// next one that it does, as the converter's settings do.
	Panner channelPannerFor(ChannelFormat channel, ChannelFormat destination, ChannelPanner choice) noexcept;
}
