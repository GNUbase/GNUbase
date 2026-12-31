TITLE: The Mackie Control's sends set their panning and their bus destination, and the routing picks the output and input busses (#194)

## What and why

The V-pots and the faders of the Mackie Control devices get the sends' panning and the bus each send goes to, and the
routing page the reference describes (Remote Control Devices pp. 19-24 and 27-29, reference manual pp. 472-473). Pages,
their order and their texts are the reference's:

- **SHIFT and LAST** (`channelSends`): one send of each channel of the channel set, six pages, level, enable, pre/post,
  pan, bus destination and all sends.
- **LAST** (`sends`): the selected channel's sends, their levels, their switches, pre-fader and where they go, then the
  next eight sends.
- **FIRST** (`routing`): five pages, the output bus, the monitoring, the input bus, the input gain and the phase.

A V-pot that picks a destination steps through the places the channel's audio can go and holds at the first and the
last; the places that the channel refuses are no choice at all. A track records from an input bus, and from an output
bus, a group or an effect channel whose audio it plays while it monitors, as the mixer's list has it.

## After the review

- A change that `channel.set` refuses no longer throws away the batch: `mackieControl.setChannels` catches the refusal
  of a route and of a send as it does of a state, so a fader move and a MUTE of the same call still apply. The cells
  themselves stop offering what would be refused: a strip whose track isn't an audio track has no input bus page cell,
  a send whose panner follows its channel's pan shows the channel's pan with a V-pot that does nothing, and a
  destination that one of the channel's direct routing slots already has (#108) is left out of the output choices.
- With FLIP, the motor faders stand at the value of the mode's cells that have no parameter of their own: a send's
  panning, a place among the destinations, and a cue send's level and panning.
- The choices cost one walk over the project's routing instead of one per destination (`RoutingReach`,
  `src/engine/document/document.h`, which `routingLoops` shares, the audio edges built once), only the page that is
  shown builds a list, and the sends of a channel share one of them.
- Two V-pot clicks of one `remoteInput` call move the choice two places: the turns flush the changes so far before the
  page is read again.
- The input bus page offers the output busses too, so a track that records from one turns on from there and its ring
  shows where it is.
- A destination that the list doesn't have, such as a bus's child or a plugin's side-chain input, shows its own name,
  and a click goes on to the first destination or, to the left, back to none.
- `mackieControl.setChannels` wants what each setting needs: a panning its mode and amount, a destination the
  destination, as a route does, so that a forgotten one no longer silently disconnects the channel.

## Tests

`tests/mackiecontrol_tests.cpp`: a batch with a fader move, a turn on the input bus page over a group's strip and a
MUTE, and the same with a linked send's pan; two routes of one call that make a loop, and a channel that is gone, still
leaving the MUTE to apply; a V-pot stepping past the destination a direct routing slot holds; FLIP on the pan page and
the bus destination page, where the device gets the position back that it moved to, and on a cue send's level and pan;
two clicks of one call moving two places; the input bus page with an output bus, a destination the list doesn't have,
and its ring; and the refusals of `mackieControl.setChannels`. All the Mackie Control cases pass
(`ctest -R "Mackie Control"`), with the studio setup page's, the routing tests of the document, the localization and
the style rules.

Part of #194
