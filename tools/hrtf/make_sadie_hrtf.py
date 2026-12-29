# SPDX-License-Identifier: GPL-3.0-or-later
"""Rebuilds resources/hrtf/sadie-ii-ku100.hrtf from the SADIE II Database's KU100 measurements.

Usage: python tools/hrtf/make_sadie_hrtf.py <D1_48K_24bit_256tap_FIR_SOFA.sofa> <output.hrtf>

The input is D1_48K_24bit_256tap_FIR_SOFA.sofa from D1_HRIR_SOFA.zip (38,151,804 bytes) in the SADIE II Database,
version 2-2, Zenodo record 12092466 (https://doi.org/10.5281/zenodo.12092466; the database is linked from
https://www.york.ac.uk/sadie-project/database.html). The SOFA file is 36,310,650 bytes with SHA-256
9af7cb19531e52fb7ae8ec92621e6ab62b1d5fe584b3742be36699a0ddb0ccd4. It holds the KU100 HRIRs at 48 kHz for all
measured directions.
Their angles are rounded to 0.1 degrees, so the script picks the measured direction closest to each point of the
26-point Lebedev grid, refusing one that is more than 0.2 degrees away. Needs numpy and h5py.

The output holds first- to fourth-order AmbiX (ACN/SN3D) binaural decoding filters with max-rE weights, one left and
one right ear filter per component, 256 taps at 48 kHz, normalized to an average power of 1 over the sphere, stored as
float32 little-endian values after the 24-byte header: "GBHRTF01", then uint32 little-endian 48000 (sample rate), 256
(taps), 2 (ears) and 4 (orders), then the filters of orders 1 to 4, each as [ear][component][tap].
"""

import struct
import sys
from pathlib import Path

import h5py
import numpy as np


SOURCE_RATE = 48000
TAPS = 256
EARS = 2
ORDERS = 4
MAX_GRID_ANGLE = 0.2

# Lebedev quadrature weights for the 26-point grid, by the number of non-zero Cartesian coordinates of a direction:
# the 6 axis points, the 12 edge midpoints and the 8 cube corners. They sum to 1 and integrate the sphere's average.
LEBEDEV26_WEIGHTS = {1: 1.0 / 21.0, 2: 4.0 / 105.0, 3: 9.0 / 280.0}


def spherical_harmonics(direction):
    """The real spherical harmonics (ACN order, SN3D) up to the fourth order, as ambisonicsGains encodes them."""
    x, y, z = direction
    z2 = z * z
    xy = x * y
    xx = x * x
    yy = y * y
    root3 = np.sqrt(3.0)
    root5 = np.sqrt(5.0)
    root35 = np.sqrt(35.0)
    return np.array(
        [
            1.0,
            y,
            z,
            x,
            root3 * xy,
            root3 * y * z,
            ((3.0 * z2) - 1.0) / 2.0,
            root3 * x * z,
            root3 / 2.0 * (xx - yy),
            np.sqrt(5.0 / 8.0) * y * ((3.0 * xx) - yy),
            np.sqrt(15.0) * xy * z,
            np.sqrt(3.0 / 8.0) * y * ((5.0 * z2) - 1.0),
            z * ((5.0 * z2) - 3.0) / 2.0,
            np.sqrt(3.0 / 8.0) * x * ((5.0 * z2) - 1.0),
            np.sqrt(15.0) / 2.0 * z * (xx - yy),
            np.sqrt(5.0 / 8.0) * x * (xx - (3.0 * yy)),
            root35 / 2.0 * xy * (xx - yy),
            np.sqrt(35.0 / 8.0) * z * y * ((3.0 * xx) - yy),
            root5 / 2.0 * xy * ((7.0 * z2) - 1.0),
            np.sqrt(5.0 / 8.0) * y * z * ((7.0 * z2) - 3.0),
            ((35.0 * z2 * z2) - (30.0 * z2) + 3.0) / 8.0,
            np.sqrt(5.0 / 8.0) * x * z * ((7.0 * z2) - 3.0),
            root5 / 4.0 * ((7.0 * z2) - 1.0) * (xx - yy),
            np.sqrt(35.0 / 8.0) * z * x * (xx - (3.0 * yy)),
            root35 / 8.0 * ((xx * xx) - (6.0 * xx * yy) + (yy * yy)),
        ]
    )


def max_re(order):
    """The max-rE weights of orders 0 to 4 for an Ambisonics order, as ambisonicsGains computes them."""
    e = np.cos(np.radians(137.9 / (order + 1.51)))
    e2 = e * e
    return np.array(
        [
            1.0,
            e,
            ((3.0 * e2) - 1.0) / 2.0,
            e * ((5.0 * e2) - 3.0) / 2.0,
            ((35.0 * e2 * e2) - (30.0 * e2) + 3.0) / 8.0,
        ]
    )


def degrees(components):
    result = []
    for component in range(components):
        order = 0
        while (order + 1) * (order + 1) <= component:
            order += 1
        result.append(order)
    return result


def dataset(file, name):
    for path in (f"Data/{name}", f"Data.{name}"):
        if path in file:
            return file[path]
    raise ValueError(f"the SOFA file has no Data/{name}")


def read_sofa(path):
    """The HRIRs [directions][ears][taps], their directions and sampling rate of a SOFA file."""
    with h5py.File(path, "r") as file:
        ir = np.array(dataset(file, "IR"), dtype=np.float64)
        if ir.ndim == 4:
            ir = ir[:, :, :, 0]
        rate = np.array(dataset(file, "SamplingRate"), dtype=np.float64).ravel()[0]
        positions = np.array(file["SourcePosition"], dtype=np.float64)
        position_type = file["SourcePosition"].attrs.get("Type", "spherical")
        if isinstance(position_type, bytes):
            position_type = position_type.decode("utf-8")
        receivers = np.array(file["ReceiverPosition"], dtype=np.float64) if "ReceiverPosition" in file else None
    positions = positions.reshape(len(positions), -1)[:, :3]
    if position_type in ("spherical", "spherical-polar"):
        azimuth = np.radians(positions[:, 0])
        elevation = np.radians(positions[:, 1])
        directions = np.stack(
            [np.cos(elevation) * np.cos(azimuth), np.cos(elevation) * np.sin(azimuth), np.sin(elevation)], axis=1
        )
    else:
        directions = positions / np.linalg.norm(positions, axis=1, keepdims=True)
    # The left ear is the receiver at positive y (left of the listener); the right one at negative y.
    if receivers is not None and receivers.shape[0] == EARS:
        receiver_y = receivers[:, 1, 0] if receivers.ndim > 2 else receivers[:, 1]
        left = int(np.argmax(receiver_y))
        right = 1 - left
    else:
        left, right = 0, 1
    ir = ir[:, [left, right], :]
    return ir, directions, rate


def grid_directions():
    """The 26 directions of the Lebedev grid: the 6 axes, the 12 edge midpoints and the 8 cube corners."""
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


def pick_grid(ir, directions):
    """The HRIRs of the measured direction closest to each of the 26 grid points, and the grid's directions."""
    grid = grid_directions()
    picked = np.zeros((len(grid),) + ir.shape[1:], dtype=ir.dtype)
    used = set()
    for point, target in enumerate(grid):
        dots = directions @ target
        closest = int(np.argmax(dots))
        angle = np.degrees(np.arccos(np.clip(dots[closest], -1.0, 1.0)))
        if angle > MAX_GRID_ANGLE:
            raise ValueError(
                f"the closest measured direction to grid point {point} is {angle:.2f} degrees away, more than "
                f"{MAX_GRID_ANGLE}"
            )
        if closest in used:
            raise ValueError("the same measured direction is closest to more than one grid point")
        used.add(closest)
        picked[point] = ir[closest]
    return picked, grid


def quadrature_weights(directions):
    weights = []
    for direction in directions:
        nonzero = int(np.count_nonzero(np.abs(direction) > 1e-6))
        if nonzero not in LEBEDEV26_WEIGHTS:
            raise ValueError("the input is not on the 26-point Lebedev grid")
        if nonzero == 1 and not np.isclose(np.max(np.abs(direction)), 1.0, atol=1e-5):
            raise ValueError("the input is not on the 26-point Lebedev grid")
        if nonzero == 2 and not np.isclose(np.max(np.abs(direction)), 1.0 / np.sqrt(2.0), atol=1e-5):
            raise ValueError("the input is not on the 26-point Lebedev grid")
        if nonzero == 3 and not np.isclose(np.max(np.abs(direction)), 1.0 / np.sqrt(3.0), atol=1e-5):
            raise ValueError("the input is not on the 26-point Lebedev grid")
        weights.append(LEBEDEV26_WEIGHTS[nonzero])
    weights = np.array(weights)
    if not np.isclose(weights.sum(), 1.0, atol=1e-9):
        raise ValueError("the input is not on the 26-point Lebedev grid")
    return weights


def build_filters(ir, directions):
    if ir.shape[0] != 26:
        raise ValueError(f"the input has {ir.shape[0]} directions, not the 26-point Lebedev grid")
    if ir.shape[2] < TAPS:
        raise ValueError(f"the input has {ir.shape[2]} taps, not at least {TAPS}")
    if ir.shape[1] != EARS:
        raise ValueError(f"the input has {ir.shape[1]} ears, not {EARS}")
    weights = quadrature_weights(directions)
    harmonics = np.array([spherical_harmonics(direction) for direction in directions])
    source = ir[:, :, :TAPS]
    orders = []
    for order in range(1, ORDERS + 1):
        components = (order + 1) * (order + 1)
        component_degrees = degrees(components)
        re_weights = max_re(order)
        filters = np.zeros((EARS, components, TAPS), dtype=np.float64)
        for component in range(components):
            degree = component_degrees[component]
            factor = weights * harmonics[:, component] * re_weights[degree] * ((2.0 * degree) + 1.0)
            for ear in range(EARS):
                filters[ear, component] = factor @ source[:, ear, :]
        power = 0.0
        for component in range(components):
            degree = component_degrees[component]
            energy = np.sum(filters[:, component, :] ** 2)
            power += energy / ((2.0 * degree) + 1.0)
        filters /= np.sqrt(power)
        orders.append(filters)
    return orders


def main(arguments):
    if len(arguments) != 2:
        sys.exit(__doc__)
    sofa = Path(arguments[0])
    output = Path(arguments[1])
    ir, directions, rate = read_sofa(sofa)
    if not np.isclose(rate, SOURCE_RATE):
        sys.exit(f"{sofa} is at {rate:g} Hz, not {SOURCE_RATE} Hz")
    ir, grid = pick_grid(ir, directions)
    orders = build_filters(ir, grid)
    with output.open("wb") as file:
        file.write(b"GBHRTF01")
        file.write(struct.pack("<4I", SOURCE_RATE, TAPS, EARS, ORDERS))
        for filters in orders:
            file.write(filters.astype("<f4").tobytes())
    print(f"Wrote {output} ({output.stat().st_size} bytes)")


if __name__ == "__main__":
    main(sys.argv[1:])
