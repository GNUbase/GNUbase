# SPDX-License-Identifier: GPL-3.0-or-later
"""Writes the small SOFA files that the tests of the Ambisonics decoder's HRTF modes read (#190).

Usage: python tools/hrtf/make_test_sofa.py <output folder>

The files hold no measured data, so their license is ours: every response is made up, an impulse with a short decay
whose delay and level differ between the ears, the way a source on one side reaches the near ear earlier and louder.
They are written to tests/data/hrtf and committed as they are (Git LFS), so the tests need neither h5py nor numpy:

- decoder-48000hz.sofa: the 26 directions the decoder needs, impulse responses of 64 taps at 48 kHz. A source on the
  left plays louder in the left ear than in the right one, and one on the right the other way round.
- decoder-44100hz.sofa: the same responses at 44.1 kHz, which the decoder resamples to the project's rate.
- decoder-48000hz-flipped.sofa: the same responses with the ears swapped, which the decoder crossfades to when another
  file takes the place of the one that plays.

Needs h5py and numpy, e.g. from a virtual environment:

    python -m venv /tmp/sofa-venv && /tmp/sofa-venv/bin/pip install h5py numpy
    /tmp/sofa-venv/bin/python tools/hrtf/make_test_sofa.py tests/data/hrtf
"""

import sys
from pathlib import Path

import h5py
import numpy as np

TAPS = 64
# The delay of the near ear's response, the extra delay of the far ear's, and its level: a source on one side arrives
# at the near ear first and loudest.
NEAR_DELAY = 4
FAR_EXTRA_DELAY = 6
FAR_LEVEL = 0.35
DECAY = 0.72

FILES = (
    (48000.0, "decoder-48000hz.sofa", False),
    (44100.0, "decoder-44100hz.sofa", False),
    (48000.0, "decoder-48000hz-flipped.sofa", True),
)


def grid_directions():
    """The 26 directions of the decoder's grid: the 6 axes, the 12 edge midpoints and the 8 cube corners."""
    directions = []
    for axis in range(3):
        for sign in (-1.0, 1.0):
            direction = [0.0, 0.0, 0.0]
            direction[axis] = sign
            directions.append(direction)
    edge = 1.0 / np.sqrt(2.0)
    for first in range(3):
        for second in range(first + 1, 3):
            for first_sign in (-1.0, 1.0):
                for second_sign in (-1.0, 1.0):
                    direction = [0.0, 0.0, 0.0]
                    direction[first] = first_sign * edge
                    direction[second] = second_sign * edge
                    directions.append(direction)
    corner = 1.0 / np.sqrt(3.0)
    for x in (-corner, corner):
        for y in (-corner, corner):
            for z in (-corner, corner):
                directions.append([x, y, z])
    return np.array(directions)


def response(delay, level):
    """An impulse at delay with a short decay after it."""
    ir = np.zeros(TAPS, dtype=np.float64)
    if delay >= TAPS:
        return ir
    ir[delay] = level
    for tap in range(1, 6):
        if delay + tap < TAPS:
            ir[delay + tap] = level * (DECAY**tap)
    return ir


def measurements(directions):
    """One response per direction and ear, the left ear first: the ear on the side of the source hears it first."""
    ir = np.zeros((len(directions), 2, TAPS), dtype=np.float64)
    for index, direction in enumerate(directions):
        near_left = direction[1] >= 0.0  # y runs to the left
        ir[index, 0] = response(
            NEAR_DELAY if near_left else NEAR_DELAY + FAR_EXTRA_DELAY, 1.0 if near_left else FAR_LEVEL
        )
        ir[index, 1] = response(
            NEAR_DELAY if not near_left else NEAR_DELAY + FAR_EXTRA_DELAY, 1.0 if not near_left else FAR_LEVEL
        )
    return ir


def dimension(sofa, name, size):
    """A netCDF dimension scale, as the SOFA format has one for each dimension of its variables."""
    scale = sofa.create_dataset(name, data=np.array([float(size)], dtype=np.float64))
    scale.make_scale(f"This is a netCDF dimension but not a netCDF variable. {size}")
    return scale


def array(sofa, name, values, dimensions, attributes):
    """A variable, with the dimensions it runs over and the attributes the SOFA format gives it."""
    data = sofa.create_dataset(name, data=np.array(values, dtype=np.float64))
    # Fixed-length ASCII, as the SOFA files that libmysofa reads hold their text: it reads an attribute's value as a
    # string, which a variable-length one is not.
    data.attrs["DIMENSION_LIST"] = np.bytes_(dimensions)
    for attribute, value in attributes.items():
        data.attrs[attribute] = np.bytes_(value)
    return data


def write(path, directions, ir, rate):
    # The version 2 object headers of HDF5 1.8 and later: the SOFA reader picks its way through the file by hand and
    # knows no other.
    with h5py.File(path, "w", libver=("v108", "v108")) as sofa:
        for attribute, value in (
            ("Conventions", "SOFA"),
            ("SOFAConventions", "SimpleFreeFieldHRIR"),
            ("SOFAConventionsVersion", "1.0"),
            ("Version", "2.1"),
            ("DataType", "FIR"),
            ("RoomType", "free field"),
            ("License", "GPL-3.0-or-later"),
        ):
            sofa.attrs[attribute] = np.bytes_(value)
        for name, size in (("I", 1), ("C", 3), ("M", len(directions)), ("R", 2), ("E", 1), ("N", TAPS)):
            dimension(sofa, name, size)
        array(sofa, "ListenerPosition", [0.0, 0.0, 0.0], "I,C", {"Type": "cartesian", "Units": "meter"})
        array(sofa, "ListenerView", [1.0, 0.0, 0.0], "I,C", {"Type": "cartesian", "Units": "meter"})
        array(sofa, "ListenerUp", [0.0, 0.0, 1.0], "I,C", {"Type": "cartesian", "Units": "meter"})
        array(sofa, "EmitterPosition", [0.0, 0.0, 0.0], "E,C,I", {"Type": "cartesian", "Units": "meter"})
        array(sofa, "SourcePosition", directions, "M,C", {"Type": "cartesian", "Units": "meter"})
        array(
            sofa,
            "ReceiverPosition",
            [[0.0, 0.09, 0.0], [0.0, -0.09, 0.0]],
            "R,C,I",
            {"Type": "cartesian", "Units": "meter"},
        )
        array(sofa, "Data.IR", ir, "M,R,N", {"Type": "FIR", "Units": "ampere"})
        array(sofa, "Data.Delay", np.zeros((len(directions), 2)), "M,R", {"Type": "delay", "Units": "second"})
        array(sofa, "Data.SamplingRate", [rate], "I", {"Units": "hertz"})


def main(arguments):
    if len(arguments) != 1:
        sys.exit(__doc__)
    folder = Path(arguments[0])
    folder.mkdir(parents=True, exist_ok=True)
    directions = grid_directions()
    ir = measurements(directions)
    for rate, name, flipped in FILES:
        path = folder / name
        write(path, directions, ir[:, ::-1, :] if flipped else ir, rate)
        print(f"Wrote {path} ({path.stat().st_size} bytes)")


if __name__ == "__main__":
    main(sys.argv[1:])
