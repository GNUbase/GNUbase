// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "plugin/plugin.h"
#include "pluginhost/formats.h"

#include <memory>
#include <string_view>

// The plugin format "test": GNUbase's test plugins (tests/plugins) adapted to the plugin API, linked into the tests'
// plugin host (gnubase-testpluginhost), into the test process, which compares hosted plugins with in-process ones, and
// into gnubase-bench, which measures hosted plugins against in-process ones. The shipped plugin host has no test
// plugins. Ids are "test:<name>": test:gain, test:synth, test:latency, test:paramstress, test:crash, test:hang,
// test:stateblob, with the parameters of tests/plugins/README.md, and
// test:stall, which only this format has: it passes its input through, and setting its parameter Stall (id 1) to a
// number of milliseconds makes it take that long once, e.g. to make one block late. Its parameter Value (id 2) does
// nothing, Resets (id 3) counts its resets, Offline (id 5) is 1 while its process mode is offline, Note Ports (id 6)
// asks the host to read the note ports again with those plugin::HostNotePorts::Rescan flags, and Note Port Name
// (id 7) renames its note port to "Notes B", so tests can see that the engine reads them again. Voices (id 8) sets
// what its Voices extension reports and asks for a voice-info rescan, Track Channels (id 9) is written by its
// TrackInfoListener, and Side-chain (id 10) shows whether its side-chain is active. Its audio ports accept mono and
// stereo layouts, it has a context menu whose actions change Value, its remote controls are one page of its first
// parameters, its Gui extension is a fake editor that records the calls and its size without any OS window, and it can
// switch ports while processing. Its state shows what reached it. The format has no files: it ignores plugin paths.
// test:rescan only this format has too: its Command parameter (id 1), set to 1, renames its Target parameter
// (id 2) and asks for an Info rescan, and set to 2, changes Target's value and asks for a Values rescan;
// test:touch, which turns a knob of its own like a plugin's editor: its Touch parameter (id 1), set to 1, begins a
// gesture on Value (id 2) and moves it to 0.5, and set to 0 ends it; Stall (id 3) is test:stall's, and each text of
// Value counts the texts asked for before; Hold (id 4), set in a block, holds the block until the host asks for the
// text of a higher value of Hold, for 2 minutes at most, and Turn (id 5) turns Value to half of what it is set to and
// then to all of it, in one block and without a gesture; test:editor, which asks its host through HostGui to resize
// (1), show (2), hide (3) or close (4) its editor; test:menu, which runs entries of its host's menu, in a request or
// outside one; test:hostmenu, which asks its host's parameter menu (HostContextMenu and HostMenuPopup) for a
// parameter; test:activatecrash, which crashes while it is activated below 48
// kHz, refuses to be above and has the number of its activations as its state; test:manyparams, with 5000 parameters
// (ids 1 to 5000) and Stall (id 0), which holds a block until its state was saved; test:lateparams, whose state has a
// value of its parameters 1 to 8 only once it processed a block with it, whose Hold (id 8) holds calls on its main
// thread or a block, and whose state can name a file that holds its loading; test:reorder, whose parameters are not
// in id order and whose state load changes that list to another such order; test:toowide, whose ports have more
// channels than the engine takes; test:wrapports, an instrument whose outputs have 0xffffffff, 2 and 1 channels, 2 for
// a host that adds them in 32 bits; test:wrapactiveports, whose outputs have 2, 2 and 1 channels until it is
// activated and 0xffffffff, 2 and 4 then, 5 both times in 32 bits; test:reportedlatency, an effect that reports
// whatever latency its Latency (id 1, up to 0xffffffff) had when it was activated and delays nothing; test:flood,
// whose Stall (id 1) is test:stall's and whose Flood (id 2), set to 1 on the audio thread, writes late answers to the
// engine's shared memory for as long as the engine keeps the connection; test:switchcrash, an instrument with further
// outputs (test:multioutput) that crashes when one is switched while its Latency (id 1) is 1; and test:notutf8, an
// instrument whose texts are Latin-1 and so no valid UTF-8.
//
// Like a format adapter, it passes on what a plugin asks of its host: a restart request, a changed latency when the
// plugin is activated, and a values rescan after a state was loaded.
namespace gnubase::testformat
{
	std::unique_ptr<pluginhost::Format> makeTestFormat();

	// A test plugin by id, not initialized, or nullptr. With 'triggerOnScan', the crash and hang plugins set their
	// trigger on init, as a scan of their file would load them (the scan's test of a plugin that crashes or hangs).
	std::unique_ptr<plugin::Plugin> createTestPlugin(
		std::string_view id, plugin::Host& host, bool triggerOnScan = false);
}
