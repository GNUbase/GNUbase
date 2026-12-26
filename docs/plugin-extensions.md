# GNUbase extensions for third-party plugins

Result of the spike #154. Status: proposed, with one extension built as a prototype: the low-latency mode for CLAP
plugins. The plugin API and its extension mechanism are described in [plugin-api.md](plugin-api.md#gnubase-extensions);
this page is about how plugins from others use what no plugin format defines.

## How a plugin opts in

A plugin never sees GNUbase's C++ plugin API. It implements the extension in the terms of its own format, and the format
adapter in the plugin host process offers it as the wrapper extension, so that the engine, the proxy and the UI have one
code path for every format and for the built-in plugins.

| Format | Opt-in | Status |
|---|---|---|
| CLAP | an extension that the plugin returns from `get_extension`, with an id `org.gnubase.<name>/<version>` | prototype: `org.gnubase.low-latency/1` |
| VST3 | what the SDK has for it where there is something (key switches, the low-latency mode), otherwise an interface with an id of GNUbase's own that the component or the controller answers in `queryInterface` | key switches mapped, the rest proposed |
| LV2 | the existing LV2 extension where there is one (inline display), otherwise an extension URI of GNUbase's | with the adapter (#149) |
| AU, FST | none: neither format has a place for a host's own extensions that plugins would use | not planned |

The rules for every extension:

- **A plugin without it loses nothing it had.** The engine always has a way for plugins that don't opt in.
- **An existing extension first.** Where the format or its community has one that says the same, the adapter maps that
  one, as with VST3's key switches and low-latency parameter, CLAP's remote controls and curve display and LV2's inline
  display. GNUbase defines its own only for the formats that have none.
- **The version is part of the id.** A published declaration never changes; a change that breaks it gets the next
  number, and the adapter asks for the newest first. A draft that isn't settled says so in its id (`.draft/<n>`), as
  CLAP's do.
- **C only, no GNUbase types.** The declaration needs nothing but the format's own headers.
- **Threads and lifecycle as the format writes them**, on each function (`[main-thread & !active]`).
- **The host process checks what the plugin hands over** like everything else from a plugin: a null function is a
  missing extension, counts and sizes are limited, texts are cut and made valid UTF-8.

## Prototype: `org.gnubase.low-latency/1`

A plugin with look-ahead delays playing live. While the user constrains the latency (reference manual p. 994,
[latency-and-monitoring.md](features/latency-and-monitoring.md)), GNUbase turns plugins off on live paths if they report
more than the threshold. A plugin with a low-latency mode is switched to it instead and keeps playing. It was chosen
because the engine, the proxy and the stub carry it already, so the prototype runs all the way from `settings.set
audio.constrainLatency` to the plugin's code and back to `channel.latency`.

The declaration is [`src/plugin/clap/lowlatency.h`](../src/plugin/clap/lowlatency.h):

```c
#define CLAP_EXT_GNUBASE_LOW_LATENCY "org.gnubase.low-latency/1"

typedef struct clap_plugin_gnubase_low_latency
{
	bool(CLAP_ABI* set)(const clap_plugin_t* plugin, bool enabled); // [main-thread & !active]
	bool(CLAP_ABI* get)(const clap_plugin_t* plugin);               // [main-thread]
} clap_plugin_gnubase_low_latency_t;
```

- `set` turns the mode on or off and returns whether the plugin did so. The host calls it only while the plugin is
  inactive and reads the latency again after the next `activate`.
- A plugin that returns false from `set` stays in the mode it was in. If it refuses to turn the mode on, the host turns
  the plugin off, like one without the mode, until its latency is no longer constrained. If it refuses to turn the mode
  off, it keeps playing in the mode. Either way the host asks again only the next time it constrains or releases it.
- `get` tells whether the mode is on. It is off in a new instance.
- The mode belongs to the session. The plugin neither saves it in its state nor changes it when a state is loaded: the
  host sets it again when it moves the plugin to another host process or reloads it.
- A plugin that still reports more than the threshold in its mode keeps playing.

What a plugin adds, next to the extensions it has:

```c
static bool set_low_latency(const clap_plugin_t* plugin, bool enabled)
{
	((my_plugin*)plugin->plugin_data)->low_latency = enabled; /* activate() leaves the look-ahead out */
	return true;
}

static bool get_low_latency(const clap_plugin_t* plugin)
{
	return ((my_plugin*)plugin->plugin_data)->low_latency;
}

static const clap_plugin_gnubase_low_latency_t low_latency = {set_low_latency, get_low_latency};

/* in get_extension */
if (strcmp(id, CLAP_EXT_GNUBASE_LOW_LATENCY) == 0)
	return &low_latency;
```

In GNUbase, the CLAP adapter (`src/pluginhost/clap`) offers `plugin::LowLatency` for a plugin that has both functions.
The test plugin `latency` has the mode: it then delays by a quarter of its Latency parameter
([tests/plugins](../tests/plugins/README.md)).

**Tests:** `tests/clap_adapter_tests.cpp` checks the calls, that a plugin without the extension or without one of its
functions has no `LowLatency`, that the mode is refused while active, and that the test plugin's latency and delay drop
and come back as through the test format. `tests/channellatency_tests.cpp` runs the test plugin in a host process,
inserted on a record-enabled channel, and switches latency constraining on and off through the engine API; another test
there has a plugin that refuses to turn the mode on, then off.

## Proposed extensions

In the order they are worth building. Each is a ticket of its own.

| Extension | What the user gets | Wrapper | CLAP | VST3 | LV2 |
|---|---|---|---|---|---|
| Low latency | dynamics and limiters keep playing while latency is constrained | `LowLatency`, done | prototype above | the parameter that the controller names for the function `LowLatencyMode` (`IParameterFunctionName`), to be mapped (#3092) | none |
| Articulation list | Import Key Switches fills an articulation map from the instrument (reference manual p. 1284) | `KeySwitches`, done | `org.gnubase.key-switches/1` | `IKeyswitchController`, mapped | none |
| Inline display | a compressor's curve or an equalizer's response in the mixer's slot | new | the draft `clap.mini-curve-display/3`, mapped | interface with the same curves | the inline-display extension, mapped |
| Controller hints | the right parameters on the quick controls and on hardware from the start | new | `org.gnubase.controller-hints/1` | interface | none |
| Seed | random generators that render the same every time (rule 6 of CLAUDE.md) | new | `org.gnubase.seed/1` | interface | none |
| Tempo map | arpeggiators and delays that know the tempo ahead | new | later | later | later |

### Articulation list

`count` and `get(index, &key_switch)` on the main thread, each with a name and a key, as the wrapper's `KeySwitches` has
them, asked again whenever the user imports, so a changed preset needs no host call. The wrapper, the proxy and the stub
exist, and the VST3 adapter fills them; for CLAP only the declaration and the adapter are missing. Articulations that
aren't chosen by a key (a program change, a controller) would need more fields, so version 1 is limited to keys. What is
left before this helps users is that Import Key Switches asks the track's running plugin instance (#1988).

### Inline display

Two formats have one already, so the adapters map those, and the wrapper extension hands over either of their contents:

- **Curves**, as CLAP's draft `clap.mini-curve-display/3` has them (`clap/ext/draft/mini-curve-display.h` in the pinned
  SDK), made for an equalizer's response or a compressor's curve in the mixer. The plugin fills in a row of values for
  each curve and says what kind it is: gain or phase response, transfer curve, gain reduction or a time series. The host
  gives the range of the axes for each kind and draws the curves itself, so the UI takes their colors from the themes, by
  kind. For VST3, which has nothing like it, GNUbase's interface has the same curves.
- **A bitmap**, only for LV2's inline-display extension: the plugin draws into it, at a height up to the one asked for,
  and asks for the next drawing with `queue_draw()`. The slot shows it as an image with the plugin's own colors. This
  would be the one thing in the UI that no style sheet reaches.

For both:

- The host process asks the plugin on its main thread, never on the audio thread, at most 30 times a second for each
  visible slot, and only if the plugin said that the content changed or, for CLAP, that it changes all the time
  (`set_dynamic`). A slow plugin delays its own host process's queries, not GNUbase.
- The content crosses the control connection as a reply. Curves are small: a value for each pixel of the slot's width,
  two bytes each. A bitmap of 200 x 60 dp at a scale of 2 is 192 KB, so its size is limited to 512 x 256 pixels. Slots
  that aren't visible aren't asked; CLAP plugins are told so (`set_observed`).
- The engine API gets a query that returns the content, so MCP and tests see what the slot shows.

As a draft, CLAP's extension can still change. The adapter asks for the version it knows, and a plugin with another one
has no display.

### Controller hints

CLAP's remote controls already give pages of eight, which GNUbase uses for the quick controls. They don't say which
parameter matters most, what kind of control suits it, or which ones belong on the same knob in different modes. Each
hint is a parameter id, a rank (0 first), a kind (knob, fader, button, encoder, pedal) and an optional standard role
(cutoff, resonance, attack, drive, mix and so on) that a hardware mapping can look for. The remote controls stay the
first choice for paging; the hints fill the quick controls of plugins without pages and choose the target of a single
control such as the modulation wheel. It is ranked after the inline display because a plugin with remote control pages
gains little.

### Seed

One function, `set(uint64_t)` on the main thread while inactive, called before every offline render with a value made
from the project and the slot, so a render with this plugin repeats bit for bit. Without it nothing changes. It costs
little to build, but only helps once plugins adopt it.

### Tempo map

Left for later. The transport segments give the tempo at each block, which is enough for most plugins. The built-in MIDI
effects use `gnubase.builtin.tempo-map`, which shares memory with the engine and can't cross to a host process, so this
needs a copy of the map in the host process and an answer to how it stays current while the user edits it.

### Considered and dropped

- **Skins and colors for plugin editors.** An editor is the plugin's own; the curves in the mixer follow the theme.
- **Direct access to the project** (tracks, markers, other plugins). It ties plugins to one host and gives third-party
  code a way around the engine API. Scripts are the way to automate the project.
- **An extension for MIDI learn or automation menus.** CLAP's and VST3's context menus cover it (#2741).

## Open questions

- **The declaration's license.** Every source file here is GPL-3.0-or-later, and `tools/check-spdx.sh` asks for it. A
  plugin under another license can't include such a header, although it may declare the same id and functions itself. If
  the headers are to be copied into any plugin, as CLAP's own MIT-licensed ones are, a maintainer has to put them under
  a permissive license.
- **CLAP's registry.** Extensions that prove useful to other hosts can be offered to CLAP as drafts; the GNUbase id
  stays valid beside the CLAP one.
