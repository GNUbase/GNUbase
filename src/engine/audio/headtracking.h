// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace gnubase::engine
{
	class CommandContext;
	class Engine;
}

namespace gnubase::engine::settings
{
	class Store;
}

// Head tracking (#190, reference manual pp. 862-866, docs/features/head-tracking.md): the orientation of the listener's
// head from an OSC server, which the Ambisonics decoder turns the monitored sound field with.
namespace gnubase::engine
{
	// The head's rotation angles in degrees, in the sense ambisonicsRotation uses: yaw turns the head to the right,
	// pitch up and roll towards the right shoulder.
	struct HeadOrientation
	{
		double yaw = 0.0;
		double pitch = 0.0;
		double roll = 0.0;
	};

	bool operator==(const HeadOrientation& a, const HeadOrientation& b);
	bool operator!=(const HeadOrientation& a, const HeadOrientation& b);

	// The orientation of the head from a quaternion (w, x, y, z) in Ambisonics' axes (x to the front, y to the left, z
	// up) that turns the head to the room. False if it is not finite or has no direction; orientation is left alone.
	bool headOrientationFromQuaternion(double w, double x, double y, double z, HeadOrientation& orientation) noexcept;

	// Applies an OSC head-tracking message (reference manual pp. 862-863) to orientation and returns true if it is one
	// of the supported messages with finite values: /head_pose (simple, ",fff" with pitch, yaw and roll, and complex,
	// ",iffffff" with a user id, a position and then pitch, yaw and roll), /rotation (",fff"), the IEM format's
	// /SceneRotator/yaw, /SceneRotator/pitch, /SceneRotator/roll (",f") and /SceneRotator/quaternions (",ffff"), and
	// the Unity and AmbiX quaternion messages /quaternions and /quaternion (",ffff"). All angles are in degrees.
	// The quaternion messages use axes with x to the front, y to the right and z down: IEM and AmbiX send the scene's
	// turn (w, -x, y, z), Unity sends the head's (w, -y, z, -x).
	// Real-time safe; no allocations.
	bool parseHeadTrackingOsc(const uint8_t* data, size_t size, HeadOrientation& orientation) noexcept;

	// Head tracking: the tracking device and its OSC port as user settings, the orientation that the device or the Head
	// Tracking window sets, and the UDP socket on which the OSC server receives its messages on 127.0.0.1. The audio
	// thread reads the orientation without waiting; the command thread owns the socket, and the receiver thread only
	// reads from it.
	class HeadTracking
	{
	public:
		// The user settings are the engine's; only the command thread reads them.
		explicit HeadTracking(const settings::Store& settings);
		~HeadTracking();
		HeadTracking(const HeadTracking&) = delete;
		HeadTracking& operator=(const HeadTracking&) = delete;

		// Registers headTracking.get, headTracking.set, headTracking.reset and headTracking.recenter.
		void registerCommands(Engine& engine);
		// Command thread, after the user settings changed: opens, restarts or closes the OSC server as they say, and
		// announces headTracking.changed when what it listens on changed, if context is given.
		void apply(CommandContext* context = nullptr);
		// Any thread, including the audio thread: the orientation now, for the decoder.
		HeadOrientation orientation() const noexcept;

	private:
		struct Impl;
		std::unique_ptr<Impl> m_impl;
	};
}
