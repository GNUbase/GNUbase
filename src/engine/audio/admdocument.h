// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/document/channelformat.h"
#include "engine/document/surroundpan.h"
#include "engine/time/tempomap.h"

#include <string>
#include <vector>

// The metadata of an ADM Broadcast Wave file (#189, docs/features/object-audio.md): the Audio Definition Model of ITU-R
// BS.2076 in the axml chunk, and the chna chunk of BS.2088, which tells what each of the file's channels is in it.
namespace gnubase::engine::adm
{
	// The channels of the file, in order: first the bed's, in its format's order, then one per object. An object's
	// objectId is the renderer input of its first channel, from 1 to 128; a bed takes one input per speaker of its
	// format and a stereo object two, the inputs after that one.
	struct Bed
	{
		std::string name;
		ChannelFormat format = ChannelFormat::None; // or None for no bed; not Ambisonics
		int objectId = 0;
	};

	// Where an object is from a frame on: it gets there at the block's end, from where the block before it ended.
	struct Block
	{
		time::Samples start = 0;
		time::Samples length = 0;
		RoomPosition position; // ADM's cartesian coordinates are the room's: x to the right, y to the front, z up
	};

	struct Object // mono
	{
		std::string name;
		int objectId = 0;
		std::vector<Block> blocks;
		uint8_t objectZones = g_objectZonesAll; // the active Object Mode zones (reference manual p. 854)
		bool speakerSnap = false;
		double objectSize = 0.0; // %
	};

	// One downmix configuration's trim and balance of the renderer (reference manual pp. 845-846, 850).
	struct TrimBalance
	{
		double surroundTrim = 0.0;
		double heightTrim = 0.0;
		double overheadBalance = 0.0;
		double listenerBalance = 0.0;
	};

	// The renderer's static trim and downmix settings (reference manual pp. 845-846, 850).
	struct RendererTrimDownmix
	{
		bool automatic = true;
		TrimBalance stereoDirect;
		TrimBalance surround51Stereo;
		TrimBalance surround512;
		TrimBalance surround514;
		TrimBalance surround71;
		std::string stereoMode = "loro";
		std::string surround51Mode = "direct";
	};

	struct Scene
	{
		std::string programme;
		Bed bed;
		std::vector<Object> objects;
		RendererTrimDownmix trimDownmix;
		double sampleRate = 48000.0;
		int bits = 24;
		time::Samples frames = 0;
	};

	std::string axml(const Scene& scene);
	std::string chna(const Scene& scene); // the chunk's bytes

	// Joins blocks that stay where they are.
	void simplify(std::vector<Block>& blocks);
}
