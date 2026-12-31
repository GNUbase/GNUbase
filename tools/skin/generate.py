# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate the GNUbase widget skin SVGs and offline review page.

Usage: python tools/skin/generate.py resources/themes
Only the Python standard library is used. Output is deterministic. tests/theme_tests.cpp checks the output.
"""

from __future__ import annotations

import html
import json
import shutil
import sys
from pathlib import Path


THEMES = {
    "gnubase": {
        "displayName": "GNUbase",
        "colors": {
            "background": "#090b18", "surface": "#101426", "surfaceRaised": "#171c32",
            "border": "#303754", "text": "#f1f4ff", "textMuted": "#aeb7d0",
            "accent": "#10dff2", "accent2": "#e12ad8", "danger": "#ff5270",
            "warning": "#ffc44d", "success": "#39ddb2",
            "meterGradientStops": [
                {"offset": 0, "color": "#10dff2"}, {"offset": 0.68, "color": "#10dff2"},
                {"offset": 0.86, "color": "#9f5cff"}, {"offset": 1, "color": "#f02bd7"},
            ],
            "trackPalette": ["#e12ad8", "#10dff2", "#9b55f5", "#22d8ca", "#ffc44d", "#ff5b72", "#8248ef", "#4f8cff"],
        },
        "radii": {"small": 3, "control": 5, "panel": 6, "round": 999},
        "borderWidths": {"hairline": 1, "control": 1, "focus": 2, "focusRing": 1},
        "fontSizes": {"micro": 8, "tiny": 9, "extraSmall": 10, "small": 11, "body": 13, "label": 12, "title": 15, "display": 20},
        "timeDisplaySizes": [32, 48, 64, 96, 128],
        "fontFamilies": {"ui": "Inter", "counter": "JetBrains Mono"},
        "glow": True,
        # Flat widgets, as the mockup shows them (#1328): toolbar and transport buttons without frames until the mouse
        # is over them or they are checked, tabs underlined, zones raised panels over the window's background, and
        # frameless mute, solo and record buttons. The other themes keep framed widgets.
        "flat": True,
        # Events in the event display, tinted in their colors as the mockup shows (#1312): how opaque a body is, the
        # shade laid over an event's color for its outline and waveform and over the accent for the outline of events
        # without a color, how opaque the selected events' light is, and how far events and their waveforms keep off
        # their lanes' edges (<waveform> takes event-inset, inside the 2dp padding every theme keeps between a waveform
        # and its event's edges, resources/styles/base.rcss). None in the other themes: opaque events in their colors,
        # outlined in the stroke color, selected ones painted over, at their lanes' full height, as before.
        "events": {"fillOpacity": 0.45, "shade": ("#ffffff", .35), "selected": .16, "inset": "2dp"},
    },
    "dark": {
        "displayName": "Dark",
        "colors": {
            "background": "#151617", "surface": "#1e2022", "surfaceRaised": "#292c2f",
            "border": "#484c50", "text": "#f3f4f5", "textMuted": "#b7bbc0",
            "accent": "#5ea7b3", "accent2": "#7896bd", "danger": "#d76a73",
            "warning": "#cda85f", "success": "#67ad8b",
            "meterGradientStops": [
                {"offset": 0, "color": "#5ea7b3"}, {"offset": 0.72, "color": "#72b399"},
                {"offset": 0.9, "color": "#cda85f"}, {"offset": 1, "color": "#d76a73"},
            ],
            "trackPalette": ["#a76f9e", "#5ea7b3", "#8174ad", "#63a99e", "#c0a15e", "#c66f76", "#7865aa", "#6689ae"],
        },
        "radii": {"small": 3, "control": 4, "panel": 5, "round": 999},
        "borderWidths": {"hairline": 1, "control": 1, "focus": 2, "focusRing": 1},
        "fontSizes": {"micro": 8, "tiny": 9, "extraSmall": 10, "small": 11, "body": 13, "label": 12, "title": 15, "display": 20},
        "timeDisplaySizes": [32, 48, 64, 96, 128],
        "fontFamilies": {"ui": "Inter", "counter": "JetBrains Mono"},
        "glow": False,
        "flat": False,
        "events": None,
    },
    "light": {
        "displayName": "Light",
        "colors": {
            "background": "#eef1f5", "surface": "#ffffff", "surfaceRaised": "#f7f9fc",
            "border": "#b9c1cc", "text": "#17202d", "textMuted": "#566273",
            "accent": "#0969da", "accent2": "#6554c0", "danger": "#c92d42",
            "warning": "#9a6500", "success": "#157f5b",
            "meterGradientStops": [
                {"offset": 0, "color": "#0b84c6"}, {"offset": 0.72, "color": "#18a078"},
                {"offset": 0.9, "color": "#d58a00"}, {"offset": 1, "color": "#d12f48"},
            ],
            "trackPalette": ["#bb2d8f", "#087fa4", "#6f42c1", "#008f83", "#a86f00", "#c83d52", "#7048c8", "#276fd3"],
        },
        "radii": {"small": 3, "control": 5, "panel": 6, "round": 999},
        "borderWidths": {"hairline": 1, "control": 1, "focus": 2, "focusRing": 1},
        "fontSizes": {"micro": 8, "tiny": 9, "extraSmall": 10, "small": 11, "body": 13, "label": 12, "title": 15, "display": 20},
        "timeDisplaySizes": [32, 48, 64, 96, 128],
        "fontFamilies": {"ui": "Inter", "counter": "JetBrains Mono"},
        "glow": False,
        "flat": False,
        "events": None,
    },
    # Black, white and bright colors that meet WCAG's enhanced contrast (7:1) for text, white borders around every
    # control and a thicker focus ring (docs/features/accessibility.md). Checked toggles keep their bright colors, and
    # their labels and the check box's marks are black on them (brightFills).
    "high-contrast": {
        "displayName": "High Contrast",
        "colors": {
            "background": "#000000", "surface": "#000000", "surfaceRaised": "#0d0d0d",
            "border": "#ffffff", "text": "#ffffff", "textMuted": "#c8c8c8",
            "accent": "#ffff00", "accent2": "#00ffff", "danger": "#ff8c8c",
            "warning": "#ffb000", "success": "#40ff80",
            "meterGradientStops": [
                {"offset": 0, "color": "#40ff80"}, {"offset": 0.72, "color": "#40ff80"},
                {"offset": 0.9, "color": "#ffff00"}, {"offset": 1, "color": "#ff8c8c"},
            ],
            "trackPalette": ["#ff80ff", "#00ffff", "#c0a0ff", "#40ffd0", "#ffd040", "#ff8c8c", "#a0a0ff", "#80c0ff"],
        },
        "radii": {"small": 2, "control": 3, "panel": 3, "round": 999},
        "borderWidths": {"hairline": 1, "control": 1, "focus": 3, "focusRing": 2},
        "fontSizes": {"micro": 8, "tiny": 9, "extraSmall": 10, "small": 11, "body": 13, "label": 12, "title": 15, "display": 20},
        "timeDisplaySizes": [32, 48, 64, 96, 128],
        "fontFamilies": {"ui": "Inter", "counter": "JetBrains Mono"},
        "glow": False,
        "flat": False,
        "brightFills": True,
        "events": None,
    },
}

# The widgets that take the keyboard focus and draw a skin of their own: each rule that gives one a skin gets a
# :focus-visible twin that adds the focus ring over it, so every state still shows while the widget has the focus.
FOCUSABLE = ("button", "listview", "valuefield", "input.checkbox", "input.radio")

NINE_NAMES = [
    "dialog", "dialog-titlebar", "panel", "panel-header", "toolbar", "display", "tooltip", "focus-ring",
    "button-normal", "button-hover", "button-pressed", "button-disabled", "button-checked",
    "button-primary-normal", "button-primary-hover", "button-primary-pressed",
    "toggle-off", "toggle-hover", "toggle-on", "toggle-mute", "toggle-solo", "toggle-record", "toggle-monitor",
    "field-normal", "field-focus", "field-disabled", "dropdown-normal", "dropdown-hover", "dropdown-open",
    "dropdown-button-normal", "dropdown-button-hover", "dropdown-button-pressed", "dropdown-button-disabled",
    "disclosure-open", "disclosure-closed",
    "menu", "menu-item-hover", "menu-separator", "list", "list-item-hover", "list-item-selected",
    "tabbar", "tab-normal", "tab-hover", "tab-active", "tab-active-bottom",
    "scrollbar-track-vertical", "scrollbar-track-horizontal", "scrollbar-thumb-vertical", "scrollbar-thumb-horizontal",
    "scrollbar-thumb-vertical-hover", "scrollbar-thumb-horizontal-hover", "slider-track", "slider-fill",
    "fader-track", "meter-background", "track-row-selected", "track-row-folder",
    "track-row-selected-hover", "track-row-folder-hover",
]

# Skins only the flat look uses: every theme has them, and the framed themes' manifests mark them "unused".
FLAT_ONLY = {"track-row-selected", "track-row-folder", "track-row-selected-hover", "track-row-folder-hover"}

FIXED_NAMES = [
    "dropdown-arrow", "checkbox-off", "checkbox-on", "checkbox-mixed", "radio-off", "radio-on",
    "slider-thumb", "fader-cap", "knob-base", "knob-pointer", "meter-fill", "meter-peak",
    "splitter-grip-vertical", "splitter-grip-horizontal",
]

SIZES = {
    "dialog": (32, 32), "dialog-titlebar": (32, 24), "panel": (24, 24), "panel-header": (24, 20),
    "toolbar": (24, 24), "display": (24, 24), "tooltip": (24, 24), "focus-ring": (20, 20),
    "button": (24, 24), "toggle": (20, 20), "field": (24, 24), "dropdown": (24, 24), "dropdown-button": (40, 24), "disclosure": (40, 24),
    "menu": (24, 24), "menu-item": (24, 20), "menu-separator": (16, 8), "list": (24, 24),
    "list-item": (24, 20), "tabbar": (24, 24), "tab": (24, 24), "scrollbar-track-vertical": (10, 24),
    "scrollbar-track-horizontal": (24, 10), "scrollbar-thumb-vertical": (10, 24),
    "scrollbar-thumb-horizontal": (24, 10), "slider-track": (24, 8), "slider-fill": (24, 8),
    "fader-track": (12, 32), "meter-background": (12, 32), "track-row": (24, 20),
    "dropdown-arrow": (12, 8), "checkbox": (18, 18), "radio": (18, 18), "slider-thumb": (16, 16),
    "fader-cap": (22, 12), "knob-base": (40, 40), "knob-pointer": (40, 40), "meter-fill": (12, 96),
    "meter-peak": (12, 4), "splitter-grip-vertical": (8, 24), "splitter-grip-horizontal": (24, 8),
}


# The track list's color strip, dp wide in the default theme (#1314).
STRIP = 5


def key_for(name: str) -> str:
    for key in sorted(SIZES, key=len, reverse=True):
        if name == key or name.startswith(key + "-"):
            return key
    raise KeyError(name)


def mix(a: str, b: str, amount: float) -> str:
    av = tuple(int(a[i:i + 2], 16) for i in (1, 3, 5))
    bv = tuple(int(b[i:i + 2], 16) for i in (1, 3, 5))
    return "#" + "".join(f"{round(x + (y - x) * amount):02x}" for x, y in zip(av, bv))


def toggle_fill(theme: dict, kind: str) -> str:
    """A checked toggle's fill: its kind's color (accent2 for toggles of no kind, such as section switches), darkened
    toward the background unless the theme keeps bright fills."""
    c = theme["colors"]
    color = {"on": c["accent2"], "mute": c["warning"], "solo": c["accent"], "record": c["danger"],
             "monitor": c["success"]}[kind]
    return color if theme.get("brightFills") else mix(color, c["background"], .10 if theme["glow"] else .24)


def on_fill(theme: dict, fill: str, default: str) -> str:
    """The color of a label or mark on a fill: the background's on a bright fill in a theme with bright fills, which
    keeps WCAG's enhanced contrast (tests/theme_tests.cpp), else the default."""
    return theme["colors"]["background"] if theme.get("brightFills") and luminance(fill) > 0.4 else default


def svg_doc(w: int, h: int, body: str) -> str:
    return ("<!-- SPDX-License-Identifier: GPL-3.0-or-later -->\n"
            f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}">\n'
            f"{body}\n</svg>\n")


def rect(w, h, fill, stroke, radius=4, sw=1, opacity=None, inset=.5):
    op = f' opacity="{opacity}"' if opacity is not None else ""
    return (f'<rect x="{inset}" y="{inset}" width="{w-2*inset}" height="{h-2*inset}" '
            f'rx="{radius}" fill="{fill}" stroke="{stroke}" stroke-width="{sw}"{op}/>')


def glow_rect(w, h, color, radius=5):
    return (f'<rect x="1.5" y="1.5" width="{w-3}" height="{h-3}" rx="{radius}" fill="none" '
            f'stroke="{color}" stroke-width="3" opacity=".12"/>'
            f'<rect x="2.5" y="2.5" width="{w-5}" height="{h-5}" rx="{max(1,radius-1)}" fill="none" '
            f'stroke="{color}" stroke-width="1" opacity=".32"/>')


def nine_svg(name: str, theme: dict) -> tuple[int, int, str, dict]:
    c = theme["colors"]
    key = key_for(name)
    w, h = SIZES[key]
    r = theme["radii"]["control"]
    bg, border = c["surfaceRaised"], c["border"]
    accent = c["accent"]
    inset = 6 if min(w, h) >= 20 else 3
    extra = ""

    if name == "dialog": bg = c["surface"]
    elif name == "dialog-titlebar":
        bg = mix(c["surfaceRaised"], c["accent2"], .10); r = theme["radii"]["panel"]
        extra = f'<line x1="1" y1="{h-1.5}" x2="{w-1}" y2="{h-1.5}" stroke="{c["accent2"]}" opacity=".5"/>'
    elif name in ("panel", "list", "menu"):
        bg = c["surface"]
    elif name in ("panel-header", "toolbar", "tabbar"):
        bg = mix(c["surface"], c["surfaceRaised"], .55)
    elif name == "display":
        bg = mix(c["background"], "#000000", .20); border = mix(c["border"], c["accent"], .20)
        if theme["flat"]:  # a raised field, lighter than its panel, without the accent line
            bg = mix(c["surfaceRaised"], c["border"], .55); border = mix(c["border"], c["surfaceRaised"], .2)
        else: extra = f'<line x1="5" y1="{h-4.5}" x2="{w-5}" y2="{h-4.5}" stroke="{c["accent"]}" opacity=".35"/>'
    elif name == "tooltip":
        bg = mix(c["surfaceRaised"], c["background"], .25); border = mix(c["border"], c["textMuted"], .25)
    elif name == "focus-ring":
        # Drawn over the widget's skin: the accent ring, and inside it a line in the background color, which shows on
        # skins filled with the accent, such as primary buttons and checked check boxes.
        ring = theme["borderWidths"]["focusRing"]
        body = (rect(w, h, "none", accent, r, ring, None, ring / 2) +
                rect(w, h, "none", c["background"], max(1, r - ring), 1, None, ring + .5))
        if theme["glow"]: body += glow_rect(w, h, accent, r)
        return w, h, svg_doc(w, h, body), {"left": inset, "top": inset, "right": inset, "bottom": inset}
    elif name.startswith("button-primary"):
        if name.endswith("normal"): bg = accent
        elif name.endswith("hover"): bg = mix(accent, "#ffffff", .16)
        else: bg = mix(accent, "#000000", .24)
        border = mix(accent, "#ffffff", .22)
        extra = glow_rect(w, h, accent, r) if theme["glow"] and not name.endswith("pressed") else ""
    elif name.startswith("button-"):
        state = name.removeprefix("button-")
        if state == "hover": bg = mix(bg, accent, .13); border = mix(border, accent, .45)
        elif state == "pressed": bg = mix(c["background"], accent, .12); border = accent
        elif state == "disabled": bg = mix(c["surface"], c["background"], .25); border = mix(border, bg, .45)
        elif state == "checked":
            bg = mix(bg, c["accent2"], .22); border = c["accent2"]
            extra = glow_rect(w, h, c["accent2"], r) if theme["glow"] else ""
    elif name.startswith("toggle-"):
        state = name.removeprefix("toggle-"); r = 3
        colors = {"on": c["accent2"], "mute": c["warning"], "solo": c["accent"], "record": c["danger"],
                  "monitor": c["success"]}
        if theme["flat"] and state in ("off", "hover"):
            bg = mix(c["surfaceRaised"], c["border"], .7 if state == "off" else 1); border = "none"
        elif state == "hover": bg = mix(bg, accent, .14); border = mix(border, accent, .5)
        elif state in colors:
            bg = toggle_fill(theme, state); border = colors[state]
            extra = glow_rect(w, h, colors[state], r) if theme["glow"] else ""
    elif name.startswith(("disclosure-", "dropdown-button-")) and not theme["flat"]:
        # Framed themes draw no arrows on buttons: their drop-down and section header buttons are the plain button,
        # in each state (flat_rules)
        state = name.split("-")[-1]
        return nine_svg("button-" + (state if state in ("hover", "pressed", "disabled") else "normal"), theme)
    elif name.startswith("disclosure-"):
        # A section header's arrow in the left slice, which doesn't stretch, pointing down while the section is open;
        # nothing else, so the header's background shows
        y = h / 2
        points = f"7,{y-2} 11,{y+2} 15,{y-2}" if name.endswith("open") else f"9,{y-4} 13,{y} 9,{y+4}"
        arrow = (f'<polyline points="{points}" fill="none" stroke="{c["textMuted"]}" stroke-width="1.5" '
                 'stroke-linecap="round" stroke-linejoin="round"/>')
        return w, h, svg_doc(w, h, arrow), {"left": 20, "top": 6, "right": 6, "bottom": 6}
    elif name.startswith("dropdown-button-"):
        # A menu button that shows a value: a field with the arrow in its right slice, which doesn't stretch across
        # (#1328); pressed a step toward the accent, disabled dimmed as a disabled field (#1342)
        bg = mix(c["surface"], c["surfaceRaised"], .7)
        stroke = c["textMuted"]
        if name.endswith("hover"): border = mix(border, accent, .55)
        elif name.endswith("pressed"): bg = mix(c["background"], accent, .24); border = mix(border, accent, .75)
        elif name.endswith("disabled"):
            bg = mix(c["surface"], c["background"], .35); border = mix(border, bg, .45)
            stroke = mix(c["textMuted"], c["surface"], .45)
        y = h / 2
        arrow = (f'<polyline points="{w-15},{y-2} {w-11},{y+2} {w-7},{y-2}" fill="none" stroke="{stroke}" '
                 'stroke-width="1.5" stroke-linecap="round" stroke-linejoin="round"/>')
        return w, h, svg_doc(w, h, rect(w, h, bg, border, r, 1, None, .5) + arrow), {"left": 6, "top": 6, "right": 20, "bottom": 6}
    elif name.startswith("field-") or name.startswith("dropdown-"):
        state = name.split("-")[-1]
        bg = mix(c["surface"], c["surfaceRaised"], .7) if theme["flat"] else mix(c["background"], c["surface"], .28)
        if state in ("focus", "open"): border = accent; extra = glow_rect(w, h, accent, r) if theme["glow"] else ""
        elif state == "hover": border = mix(border, accent, .55)
        elif state == "disabled": bg = mix(c["surface"], c["background"], .35); border = mix(border, bg, .45)
    elif name == "menu-item-hover" or name == "list-item-hover" or name == "tab-hover":
        bg = mix(c["surfaceRaised"], accent, .12); border = "none"; r = 2
    elif name == "menu-separator":
        bg = "none"; border = "none"; r = 0; inset = 2
        extra = f'<line x1="2" y1="{h/2+.5}" x2="{w-2}" y2="{h/2+.5}" stroke="{c["border"]}"/>'
    elif name == "list-item-selected" and theme["flat"]:
        # The mockup's selection: a tint of the second accent, outlined in it
        bg = mix(c["surfaceRaised"], c["accent2"], .2); border = mix(c["accent2"], c["text"], .1); r = 3
    elif name == "list-item-selected":
        bg = mix(c["surfaceRaised"], accent, .25); border = accent; r = 2
        extra = f'<rect x=".5" y="2" width="2" height="{h-4}" rx="1" fill="{accent}"/>'
        if theme["glow"]: extra += glow_rect(w, h, accent, 2)
    elif name == "tab-active":
        bg = c["surfaceRaised"]; border = c["border"]
        extra = f'<rect x="2" y="{h-3}" width="{w-4}" height="2" rx="1" fill="{accent}"/>'
        if theme["glow"]: extra += f'<rect x="4" y="{h-4}" width="{w-8}" height="3" fill="{accent}" opacity=".16"/>'
    elif name == "tab-active-bottom":
        # The active tab of a tab bar below its panels (tabbar="bottom"): its marker at the top, the side next to them
        bg = c["surfaceRaised"]; border = c["border"]
        extra = f'<rect x="2" y="1" width="{w-4}" height="2" rx="1" fill="{accent}"/>'
        if theme["glow"]: extra += f'<rect x="4" y="1" width="{w-8}" height="3" fill="{accent}" opacity=".16"/>'
    elif name == "tab-normal":
        bg = mix(c["surface"], c["surfaceRaised"], .4); border = "none"
    elif name.startswith("scrollbar-track"):
        bg = mix(c["background"], c["surface"], .35); border = mix(c["border"], bg, .6); r = min(w,h)/2
    elif name.startswith("scrollbar-thumb"):
        hover = name.endswith("hover"); bg = mix(c["border"], accent, .42 if hover else .12); border = "none"; r = min(w,h)/2; inset = 2
    elif name == "slider-track":
        bg = mix(c["background"], c["border"], .30); border = c["border"]; r = 4; inset = 1
    elif name == "slider-fill":
        bg = accent; border = mix(accent, "#ffffff", .12); r = 4; inset = 1
        if theme["glow"]: extra = glow_rect(w, h, accent, 4)
    elif name == "fader-track" and theme["flat"]:
        # A thin slot down the middle, no box around it; its round ends in the corners, which don't stretch (#1342)
        bg = "none"; border = "none"; r = 0
        extra = f'<rect x="{w/2-2}" y="2" width="4" height="{h-4}" rx="2" fill="{mix(c["background"], "#000000", .3)}"/>'
        main = f'<rect x="0" y="0" width="{w}" height="{h}" rx="{r}" fill="{bg}"/>'
        return w, h, svg_doc(w, h, main + extra), {"left": 2, "top": 4, "right": 2, "bottom": 4}
    elif name == "fader-track":
        bg = mix(c["background"], "#000000", .12); border = c["border"]; r = 4; inset = 2
        extra = f'<line x1="{w/2+.5}" y1="4" x2="{w/2+.5}" y2="{h-4}" stroke="{mix(c["border"], c["textMuted"], .3)}"/>'
    elif name.startswith("track-row-"):
        # Drawn over a track list row's color strip stretched across the row (#1314): the row's own color, mostly
        # opaque, lets the track's color through as a tint, and leaves it whole in the strip at the left and, for the
        # selected row, in a line around it. A hovered row lets more of the track's color through (#1800).
        state = name.removeprefix("track-row-")
        hover = state.endswith("-hover")
        if hover:
            state = state.removesuffix("-hover")
        selected = state == "selected"
        top = 1 if selected else 0
        tint = (.24 if selected else .2) + (.06 if hover else 0)
        radius = max(1, r - 1) if selected else 0
        body = (f'<rect x="{STRIP}" y="{top}" width="{w - STRIP - top}" height="{h - 2 * top}" rx="{radius}" '
                f'fill="{c["surfaceRaised"]}" fill-opacity="{1 - tint:g}"/>')
        # The corners, the strip included, lie wholly inside the insets.
        inset = max(3, top + radius + 1)
        return w, h, svg_doc(w, h, body), {"left": STRIP + radius + 2, "top": inset, "right": inset, "bottom": inset}
    elif name == "meter-background":
        bg = mix(c["background"], "#000000", .18); border = c["border"]; r = 3; inset = 1
        extra = "".join(f'<line x1="2" y1="{y+.5}" x2="{w-2}" y2="{y+.5}" stroke="{c["border"]}" opacity=".45"/>' for y in range(7, h-2, 7))

    main = rect(w, h, bg, border, r, 1, None, .5) if border != "none" else f'<rect x="0" y="0" width="{w}" height="{h}" rx="{r}" fill="{bg}"/>'
    body = main + extra
    return w, h, svg_doc(w, h, body), {"left": inset, "top": inset, "right": inset, "bottom": inset}


def fixed_svg(name: str, theme: dict) -> tuple[int, int, str]:
    c = theme["colors"]; key = key_for(name); w, h = SIZES[key]
    accent, bg, border = c["accent"], c["surfaceRaised"], c["border"]
    body = ""
    if name == "dropdown-arrow":
        body = f'<polyline points="2,2 6,6 10,2" fill="none" stroke="{c["textMuted"]}" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"/>'
    elif name.startswith("checkbox-"):
        state = name.split("-")[-1]
        body = rect(w, h, accent if state != "off" else bg, accent if state != "off" else border, 4)
        mark = on_fill(theme, accent, "#ffffff")
        if state == "on": body += f'<polyline points="4.5,9 7.5,12 13.5,5.5" fill="none" stroke="{mark}" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"/>'
        elif state == "mixed": body += f'<line x1="5" y1="9" x2="13" y2="9" stroke="{mark}" stroke-width="2" stroke-linecap="round"/>'
    elif name.startswith("radio-"):
        body = f'<circle cx="9" cy="9" r="7.5" fill="{bg}" stroke="{accent if name.endswith("on") else border}"/>'
        if name.endswith("on"): body += f'<circle cx="9" cy="9" r="4" fill="{accent}"/>'
    elif name == "slider-thumb":
        if theme["glow"]: body += f'<circle cx="8" cy="8" r="7" fill="{accent}" opacity=".14"/>'
        body += f'<circle cx="8" cy="8" r="5.5" fill="{accent}" stroke="{mix(accent,"#ffffff",.3)}"/>'
        body += '<circle cx="6.5" cy="6.5" r="1.2" fill="#ffffff" opacity=".6"/>'
    elif name == "fader-cap" and theme["flat"]:
        # A light cap with grip lines, as on a hardware fader
        light = mix(c["text"], c["textMuted"], .35)
        body = (f'<defs><linearGradient id="cap" x1="0" y1="0" x2="0" y2="1"><stop offset="0%" stop-color="{light}"/>'
                f'<stop offset="100%" stop-color="{mix(light, c["border"], .45)}"/></linearGradient></defs>')
        body += f'<rect x=".5" y=".5" width="{w-1}" height="{h-1}" rx="2.5" fill="url(#cap)" stroke="{mix(c["border"], "#000000", .2)}"/>'
        body += "".join(f'<line x1="5" y1="{y+.5}" x2="{w-5}" y2="{y+.5}" stroke="{c["background"]}" opacity=".55"/>'
                        for y in (3, h // 2, h - 4))
    elif name == "fader-cap":
        body = rect(w, h, mix(bg, accent, .10), mix(border, accent, .45), 3)
        body += f'<line x1="5" y1="{h/2+.5}" x2="{w-5}" y2="{h/2+.5}" stroke="{accent}"/>'
    elif name == "knob-base" and theme["flat"]:
        # A ring around a dark body, without the fixed accent arc and the gloss
        body = f'<circle cx="20" cy="20" r="17" fill="none" stroke="{c["border"]}" stroke-width="3" stroke-dasharray="68 22" transform="rotate(135 20 20)" stroke-linecap="round"/>'
        body += f'<circle cx="20" cy="20" r="13" fill="{mix(c["surface"], c["background"], .4)}" stroke="{mix(c["border"], c["surfaceRaised"], .3)}"/>'
    elif name == "knob-base":
        body = f'<circle cx="20" cy="20" r="17" fill="none" stroke="{c["border"]}" stroke-width="3" stroke-dasharray="68 22" transform="rotate(135 20 20)"/>'
        body += f'<circle cx="20" cy="20" r="13.5" fill="{mix(bg,c["background"],.22)}" stroke="{border}"/>'
        body += f'<path d="M8 29 A15 15 0 0 1 11 9" fill="none" stroke="{accent}" stroke-width="2" stroke-linecap="round" opacity=".9"/>'
        body += '<ellipse cx="16" cy="14" rx="5" ry="3" fill="#ffffff" opacity=".06" transform="rotate(-28 16 14)"/>'
    elif name == "knob-pointer":
        body = f'<line x1="20" y1="20" x2="20" y2="9" stroke="{c["text"]}" stroke-width="2" stroke-linecap="round"/>'
        body += f'<circle cx="20" cy="20" r="2" fill="{accent}"/>'
    elif name == "meter-fill":
        stops = "".join(f'<stop offset="{s["offset"]*100:g}%" stop-color="{s["color"]}"/>' for s in c["meterGradientStops"])
        body = f'<defs><linearGradient id="meter" x1="0" y1="1" x2="0" y2="0">{stops}</linearGradient></defs>'
        if theme["glow"]: body += '<rect x="1" y="0" width="10" height="96" rx="3" fill="url(#meter)" opacity=".18"/>'
        body += '<rect x="3" y="0" width="6" height="96" rx="2" fill="url(#meter)"/>'
        body += "".join(f'<line x1="3" y1="{y+.5}" x2="9" y2="{y+.5}" stroke="{c["background"]}" opacity=".35"/>' for y in range(7, 95, 7))
    elif name == "meter-peak":
        body = f'<rect x="1" y="1" width="10" height="2" rx="1" fill="{c["danger"]}"/>'
    elif name.startswith("splitter-grip"):
        if name.endswith("vertical"):
            body = "".join(f'<circle cx="4" cy="{y}" r="1" fill="{c["textMuted"]}" opacity=".7"/>' for y in (7,12,17))
        else:
            body = "".join(f'<circle cx="{x}" cy="4" r="1" fill="{c["textMuted"]}" opacity=".7"/>' for x in (7,12,17))
    return w, h, svg_doc(w, h, body)


def tokens_for(theme: dict) -> dict:
    result = dict(theme["colors"])
    result["cornerRadii"] = theme["radii"]
    result["borderWidths"] = theme["borderWidths"]
    result["fontSizes"] = theme["fontSizes"]
    result["timeDisplaySizes"] = theme["timeDisplaySizes"]
    result["fontFamilies"] = theme["fontFamilies"]
    return result


def luminance(color: str) -> float:
    """Relative luminance of a #rrggbb color, 0 for black to 1 for white."""
    def linear(channel: int) -> float:
        c = channel / 255
        return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4
    r, g, b = (int(color[i:i + 2], 16) for i in (1, 3, 5))
    return 0.2126 * linear(r) + 0.7152 * linear(g) + 0.0722 * linear(b)


def flat_rules(theme: dict, skin, on_accent: str) -> list:
    """The flat widgets' rules (#1328): a flat theme's look, or the framed look the other themes keep.

    Every theme gets the same selectors (tests/theme_tests.cpp): a flat theme the first declarations of each pair,
    the others the second, which give the widgets what the general rules before them already give, so those themes
    look as before: their drop-down button and disclosure skins are the plain button's (nine_svg). An empty block is
    for a rule only a flat theme needs. Besides colors and decorators the flat look
    sets only border radii and the padding that makes room for a drop-down or disclosure arrow.

    Bars' rules skip toggle and primary buttons, which keep their own skins in every theme, and list each state in
    the general rules' order, so the same state wins in a bar as elsewhere. They reach the transport's sections, not
    the setup pane that is filled into the transport bar and the transport panel with them, so it keeps framed buttons
    as the other setup panes do (#1342). Bars' buttons take no focus from the keyboard (resources/styles/base.rcss),
    but they show the ring when they have it, as everywhere: each rule that gives a FOCUSABLE widget a skin in either
    look gets a :focus-visible twin with the ring, in every theme, after all the rules. A look that leaves the skin
    to the cascade names it in an optional fourth element, (flat, framed), for its twin.
    """
    c = theme["colors"]
    accent, r, widths = c["accent"], theme["radii"], theme["borderWidths"]
    dim = mix(c["textMuted"], c["surface"], .45)
    pressed = mix(c["background"], accent, .24)
    row = c["surfaceRaised"]
    bar_tone = mix(c["background"], c["surface"], .4)
    record = c["danger"]

    def bars(more: str = "", state: str = "", tail: str = "") -> str:
        """The plain buttons in toolbars and the transport's sections, with more classes or attributes, a state and a
        tail. The transport panel is a toolbar too, with the setup pane inside."""
        return ", ".join(f"{bar} button{more}:not(.toggle):not(.primary){state}{tail}"
                         for bar in (".toolbar:not(.transport)", ".transport .transport-section"))

    pairs = [
        # Menu bar and toolbars in the window's dark tone, the zones' panels lighter below them
        ("menubar", {"background-color": bar_tone}, {}),
        (".toolbar", {"decorator": "none", "background-color": bar_tone}, {"decorator": skin("toolbar")}),
        # Their buttons: no frame, muted until the mouse is over them, a soft fill under it, the accent when checked
        (bars(), {"decorator": "none", "background-color": "transparent", "border-radius": f"{r['control']}dp",
                  "color": c["textMuted"]},
         {"decorator": skin("button-normal"), "color": c["text"]}),
        (bars(tail=" svg.icon"), {"image-color": c["textMuted"]}, {"image-color": c["text"]}),
        # Menu buttons that show a value (snap type, grid type) look like drop-down fields, with the arrow
        (bars("[menu]"), {"decorator": skin("dropdown-button-normal"), "color": c["text"], "text-align": "left",
                          "padding-right": "22dp"},
         {"decorator": skin("dropdown-button-normal")}),
        (bars(".icon-only[menu]"), {"decorator": "none", "padding-right": "0", "text-align": "center"}, {},
         ("none", skin("dropdown-button-normal"))),
        (bars(state=":hover"), {"decorator": "none", "background-color": mix(c["surfaceRaised"], accent, .14),
                                "color": c["text"]},
         {"decorator": skin("button-hover")}),
        (bars(state=":hover", tail=" svg.icon"), {"image-color": c["text"]}, {"image-color": c["text"]}),
        (bars("[menu]", ":hover"), {"decorator": skin("dropdown-button-hover")},
         {"decorator": skin("dropdown-button-hover")}),
        (bars(".icon-only[menu]", ":hover"), {"decorator": "none"}, {}, ("none", skin("dropdown-button-hover"))),
        (bars(state=":active"), {"decorator": "none", "background-color": pressed},
         {"decorator": skin("button-pressed")}),
        (bars("[menu]", ":active"), {"decorator": skin("dropdown-button-pressed")},
         {"decorator": skin("dropdown-button-pressed")}),
        (bars(".checked[menu]"), {"decorator": "none"}, {"decorator": skin("button-checked")}),
        (bars(".checked"), {"decorator": "none", "background-color": accent + "2e", "color": accent},
         {"decorator": skin("button-checked")}),
        (bars(".checked", tail=" svg.icon"), {"image-color": accent}, {"image-color": c["text"]}),
        (bars(".suspended"), {"decorator": "none", "background-color": "transparent", "color": c["warning"]},
         {"decorator": skin("button-normal"), "color": c["warning"]}),
        (bars(".tapping"), {"decorator": "none", "background-color": pressed}, {"decorator": skin("button-pressed")}),
        (bars(state=":disabled"), {"decorator": "none", "background-color": "transparent", "color": dim},
         {"decorator": skin("button-disabled"), "color": c["textMuted"]}),
        (bars(state=":disabled", tail=" svg.icon"), {"image-color": dim}, {"image-color": c["textMuted"]}),
        # A disabled menu button keeps its field, dimmed, as the padding for its arrow stays
        (bars("[menu]", ":disabled"), {"decorator": skin("dropdown-button-disabled"), "color": dim},
         {"decorator": skin("dropdown-button-disabled"), "color": c["textMuted"]}),
        # Icon-only menu buttons keep no field when pressed or disabled either, the arrow being their icon
        (bars(".icon-only[menu]", ":active"), {"decorator": "none"}, {}, ("none", skin("dropdown-button-pressed"))),
        (bars(".icon-only[menu]", ":disabled"), {"decorator": "none"}, {}),
        # Start in the accent, filled while playing; Record in the danger color, filled while recording
        (".transport #start svg.icon", {"image-color": accent}, {"image-color": c["text"]}),
        (".transport button#start.checked", {"decorator": "none", "background-color": accent},
         {"decorator": skin("button-checked")}),
        (".transport #start.checked svg.icon", {"image-color": on_accent}, {"image-color": c["text"]}),
        (".transport #record svg.icon", {"image-color": record}, {"image-color": c["text"]}),
        (".transport button#record.checked", {"decorator": "none", "background-color": record},
         {"decorator": skin("button-checked")}),
        (".transport #record.checked svg.icon", {"image-color": "#ffffff"}, {"image-color": c["text"]}),
        # A recording that waits for the end of the pre-roll or the punch in (#2039): Record filled with the record
        # color at a quarter opacity, pressed in the skinned themes
        (".transport button#record.waiting", {"decorator": "none", "background-color": record + "40"},
         {"decorator": skin("button-pressed")}),
        # The primary time display bold and in the titles' size; the position displays' height follows it (#1342). A
        # larger one would push the transport bar's last controls out of 1280 dp (#1450, #1315)
        (".transport .primary-time", {"color": c["text"], "font-weight": "600",
                                      "font-size": f"{theme['fontSizes']['title']}dp"}, {}),
        # Tabs: no boxes, the selected one's name bright over an accent line
        ("tabset tabs", {"decorator": "none", "background-color": c["surface"]}, {"decorator": skin("tabbar")}),
        ("tabset tab", {"decorator": "none", "color": c["textMuted"], "border-bottom-width": "2dp",
                        "border-bottom-color": "transparent"},
         {"decorator": skin("tab-normal"), "color": c["textMuted"]}),
        ("tabset tab:hover", {"decorator": "none", "color": c["text"]},
         {"decorator": skin("tab-hover"), "color": c["text"]}),
        ("tabset tab:selected", {"decorator": "none", "color": c["text"], "border-bottom-color": accent},
         {"decorator": skin("tab-active"), "color": c["text"]}),
        # In a tab bar below its panels the marker moves to the tab's top, the side next to them
        ("[tabbar=bottom] tabset tab", {"border-top-width": "2dp", "border-top-color": "transparent",
                                        "border-bottom-width": "0"}, {}),
        ("[tabbar=bottom] tabset tab:selected", {"decorator": "none", "border-top-color": accent,
                                                "border-bottom-color": "transparent"},
         {"decorator": skin("tab-active-bottom")}),
        # Zones are raised panels with rounded corners, the window's background showing between them; the zone with
        # the keyboard focus framed more quietly
        (".docking [zone]", {"background-color": c["surface"], "border-radius": f"{r['panel']}dp"}, {}),
        (".docking .zone-frame", {"border-width": f"{widths['hairline']}dp", "border-color": accent + "8c",
                                  "border-radius": f"{r['panel']}dp"}, {}),
        # The event display's lanes on the panels' surface, the track list beside them a step lighter
        (".event-display", {"background-color": c["surface"]}, {}),
        (".track-list", {"background-color": mix(c["surface"], c["surfaceRaised"], .5)}, {}),
        # Track list rows: each a raised row, the window's background between them, the selected one lit
        (".track-list listitem", {"background-color": row, "border-bottom-color": c["background"]}, {}),
        (".track-list listitem:hover", {"decorator": "none", "background-color": mix(row, c["text"], .04)},
         {}),
        (".track-list listitem.selected", {"decorator": skin("list-item-selected")}, {}),
        # The color strip a bar at the row's left edge; a folder's row tinted in its color and the selected row lit in
        # its track's color, outlined in it (#1314). The strip stretches across the row, and a skin in the row's
        # color over it lets the track's color through. A folder's row the code colorizes (Colorize Folder Tracks,
        # #553) has its own tint and keeps the bar. A track without a color keeps the selection above. The
        # strip is positioned, so it paints over what flows in the row: what comes after it in the row is positioned
        # too and paints over it in order, and the folder's toggle, which comes before it, is lifted above it. No
        # row is a stacking context of its own, which would keep a drop-down list in the controls under the rows
        # below it; the controls' select boxes are lifted above the folder toggles (#1800).
        (".track-list .track-color", {"width": f"{STRIP}dp"}, {}),
        (".track-list .track-name, .track-list .track-name-field, .track-list .track-versions-toggle, "
         ".track-list .track-controls", {"position": "relative"}, {}),
        (".track-list listitem > .tree-toggle", {"position": "relative", "z-index": "0.5"}, {}),
        (".track-list .track-name", {"font-weight": "500"}, {}),
        # The row's buttons compact in the flat look, as the mockup shows them (#1800)
        (".track-list .track-controls button", {"width": "20dp", "height": "18dp"}, {}),
        (".track-list listitem[type=folder]:not(.colorized) .track-color[color]",
         {"width": "auto", "right": "0", "decorator": skin("track-row-folder")}, {}),
        (".track-list listitem.selected[type] .track-color[color]",
         {"width": "auto", "right": "0", "border-radius": f"{r['control']}dp", "decorator": skin("track-row-selected")},
         {}),
        # A colored folder or selected row changes its skin under the mouse (#1800)
        (".track-list listitem[type=folder]:not(.colorized):hover .track-color[color]",
         {"decorator": skin("track-row-folder-hover")}, {}),
        (".track-list listitem.selected[type]:hover .track-color[color]",
         {"decorator": skin("track-row-selected-hover")}, {}),
        # Record Enable in the record color while it is off, as the transport's Record
        (".track-list .track-controls button[control=record]:not(.checked) svg.icon", {"image-color": record}, {}),
        (".track-list .track-controls button[control=chordRecord]:not(.checked) svg.icon", {"image-color": record}, {}),
        # The inspector's track name in the titles' font over its sections, not in a display, after a swatch in the
        # track's color, which a track without a color doesn't have (#1316)
        (".inspector-header .inspector-color[color]", {"display": "block", "border-radius": f"{r['small']}dp"}, {}),
        (".inspector-header textdisplay", {"decorator": "none", "font-family": theme["fontFamilies"]["ui"],
                                           "font-size": f"{theme['fontSizes']['title']}dp", "font-weight": "600"}, {}),
        # Inspector sections: a bold name after a disclosure arrow, pointing down while the section is open, without a
        # bar under it until the mouse is over it (#1316)
        (".inspector-section button.section-header",
         {"decorator": skin("disclosure-open"), "background-color": "transparent",
          "border-radius": f"{r['control']}dp", "color": c["text"], "font-weight": "600", "padding-left": "22dp"},
         {"decorator": skin("disclosure-open"), "color": c["text"]}),
        (".inspector-section.collapsed button.section-header", {"decorator": skin("disclosure-closed")},
         {"decorator": skin("disclosure-closed")}),
        (".inspector-section button.section-header:hover",
         {"background-color": mix(c["surfaceRaised"], accent, .1)}, {"decorator": skin("button-hover")}),
        (".inspector-section button.section-header:active", {"background-color": pressed},
         {"decorator": skin("button-pressed")}),
        # Mixer channel strips as raised panels, a line of the window's background between them; the transport bar's
        # time displays as plain digits
        (".mixer-channel", {"background-color": c["surfaceRaised"], "border-radius": f"{r['panel']}dp",
                            "border-right-color": c["background"]}, {}),
        (".mixer-channel-name", {"font-weight": "600"}, {}),
        # A selected strip lit in the second accent and outlined in it, as the track list's selected row (#1317)
        (".mixer-channel.selected", {"decorator": skin("list-item-selected"), "border-right-color": c["background"]},
         {}),
        # The strip's Edit Channel Settings button in the toggles' look, beside the mute and solo buttons, and its
        # fader's and meter's marks muted (#1317)
        (".mixer-channel button.mixer-edit", {"decorator": skin("toggle-off"), "color": c["textMuted"]}, {},
         (skin("toggle-off"), skin("button-normal"))),
        (".mixer-channel button.mixer-edit:hover", {"decorator": skin("toggle-hover"), "color": c["text"]}, {},
         (skin("toggle-hover"), skin("button-hover"))),
        (".mixer-channel button.mixer-edit:active", {"decorator": skin("button-pressed")}, {},
         (skin("button-pressed"), skin("button-pressed"))),
        (".mixer-fader-scale span, .mixer-meter-scale span", {"color": c["textMuted"]}, {}),
        # The info line's values as plain bright text after their muted labels, and thin lines between the info line's
        # and the status line's fields, before each field after a shown one (#1316). Each line in the middle of the
        # space between two fields, which stays about as wide as without the lines: wider, the info line's last fields
        # no longer fit a 1024-pixel window. The values in the UI font, and the selected event's color as a swatch
        # before its name, which an event without a color of its own or of its track doesn't have. The swatch takes its
        # room (10 dp and 6 dp after it, base.rcss) from the name's least width, so the fields stay where they were
        (".info-line .info-field textdisplay", {"decorator": "none", "font-family": theme["fontFamilies"]["ui"]}, {}),
        (".info-line .info-color[color]", {"display": "block", "border-radius": f"{r['small']}dp"}, {}),
        (".info-line textdisplay[field=name]", {"min-width": "104dp"}, {}),
        (".info-line .info-field, .status-line .status-field", {"margin-right": "6dp"}, {}),
        (".info-line .info-field:not(.unavailable):not(.hidden) ~ .info-field, "
         ".status-line .status-field:not(.hidden) ~ .status-field",
         {"border-left-width": f"{widths['hairline']}dp", "border-left-color": c["border"], "padding-left": "6dp"},
         {}),
        (".transport .display", {"decorator": "none"}, {}),
        # The tempo too, a value field the general rules give the displays' skin (#1342)
        (".transport .transport-section valuefield", {"decorator": "none"}, {"decorator": skin("display")}),
    ]
    ring = skin("focus-ring")
    rules, twins = [], []
    for selector, flat_look, framed, *under in pairs:
        look = flat_look if theme["flat"] else framed
        rules.append((selector, look))
        parts = [part + ":focus-visible" for part in selector.split(", ") if focusable(part)]
        if parts and ("decorator" in flat_look or "decorator" in framed):
            decorator = look.get("decorator", under[0][0 if theme["flat"] else 1] if under else "none")
            twins.append((", ".join(parts), {"decorator": ring if decorator == "none" else f"{ring}, {decorator}"}))
    return rules + twins


def theme_rcss(name: str, theme: dict, manifest: dict) -> str:
    """The theme's style sheet: colors, fonts and skins for every widget state, inside the theme's media query.

    resources/styles holds the layout; ui::Themes gives every document both (docs/features/themes.md).
    """
    c = theme["colors"]
    sizes = theme["fontSizes"]
    fonts = theme["fontFamilies"]
    widths = theme["borderWidths"]
    assets = manifest["assets"]
    # Text on an accent-colored fill: dark on a light accent, white on a dark one.
    on_accent = c["background"] if luminance(c["accent"]) > 0.4 else "#ffffff"
    # The piano keyboard's light and dark colors, the same way round in light themes as in dark ones.
    ivory, ebony = sorted((c["text"], c["background"]), key=luminance, reverse=True)

    events = theme["events"]

    def alpha(opacity: float) -> str:
        """An opacity from 0 to 1 as the two hex digits of a color's alpha."""
        return f"{round(opacity * 255):02x}"

    if events is None:
        event_look = {"lanes": {"own-fill-opacity": "1", "own-color-tint": "none"}, "tint": "none", "inset": "0dp",
                      "selected": {"color": mix(c["surfaceRaised"], c["accent"], .7), "stroke-color": c["text"]}}
    else:
        shade, strength = events["shade"]
        tint = shade + alpha(strength)
        event_look = {
            "lanes": {"color": c["accent"] + alpha(events["fillOpacity"]),
                      "stroke-color": mix(c["accent"], shade, strength),
                      "own-fill-opacity": f"{events['fillOpacity']:g}", "own-color-tint": tint},
            "tint": tint,
            "inset": events["inset"],
            "selected": {"color": c["text"] + alpha(events["selected"]), "stroke-color": c["text"]},
        }

    # The key and drum editors' locators: as they are, while cycle mode is on, and with the right one before the left
    locator_looks = (("", c["textMuted"]), (".cycle", c["accent"]), (".reversed", c["danger"]))

    def skin(asset: str) -> str:
        item = assets[asset]
        if "slice" not in item:
            return f"svg({item['file']})"
        s = item["slice"]
        return f"svg-ninepatch({item['file']}, {s['top']} {s['right']} {s['bottom']} {s['left']})"

    rules = [
        ("body", {"background-color": c["background"], "color": c["text"], "font-family": fonts["ui"],
                  "font-size": f"{sizes['body']}dp"}),
        ("h1", {"font-size": f"{sizes['title']}dp", "font-weight": "600"}),
        ("h2", {"font-size": f"{sizes['body']}dp", "font-weight": "600"}),
        (".text-small", {"font-size": f"{sizes['small']}dp", "color": c["textMuted"]}),
        (".text-label", {"font-size": f"{sizes['label']}dp"}),
        (".text-title", {"font-size": f"{sizes['title']}dp", "font-weight": "600"}),
        (".text-display", {"font-size": f"{sizes['display']}dp", "font-weight": "600"}),
        (".text-muted", {"color": c["textMuted"]}),
        (".text-accent", {"color": c["accent"]}),
        (".counter", {"font-family": fonts["counter"]}),
        ("svg.icon", {"image-color": c["text"]}),
        ("svg.icon.accent", {"image-color": c["accent"]}),
        ("svg.icon.muted", {"image-color": c["textMuted"]}),
        ("svg.icon.danger", {"image-color": c["danger"]}),
        ("svg.icon.warning", {"image-color": c["warning"]}),
        # Containers
        (".dialog, dialog", {"decorator": skin("dialog")}),
        (".dialog-titlebar", {"decorator": skin("dialog-titlebar"), "font-weight": "600"}),
        (".panel", {"decorator": skin("panel")}),
        (".panel-header", {"decorator": skin("panel-header"), "color": c["textMuted"],
                           "font-size": f"{sizes['label']}dp"}),
        (".toolbar", {"decorator": skin("toolbar")}),
        (".display, valuefield", {"decorator": skin("display"), "font-family": fonts["counter"], "color": c["text"]}),
        (".tooltip, tooltip", {"decorator": skin("tooltip"), "font-size": f"{sizes['small']}dp"}),
        (".focus-ring", {"decorator": skin("focus-ring")}),
        # Menus and lists, the drop-down list's too
        (".menu, menu, select selectbox", {"decorator": skin("menu")}),
        (".menu-item:hover, menuitem:hover, menuitem:focus-visible, select selectbox option:hover",
         {"decorator": skin("menu-item-hover")}),
        ("menuitem:disabled", {"color": c["textMuted"]}),
        ("menuitem.checked", {"color": c["accent"]}),
        (".menu-separator, menuseparator", {"decorator": skin("menu-separator")}),
        (".list, listview", {"decorator": skin("list")}),
        (".list-item:hover, listitem:hover, listview tbody tr:hover", {"decorator": skin("list-item-hover")}),
        (".list-item.selected, listitem.selected, listview tr.selected, select selectbox option:checked",
         {"decorator": skin("list-item-selected")}),
        # Where a drop goes in a list: before or after a row, or into a folder's (docs/features/plugin-manager.md)
        ("listitem.drop-before", {"border-top-color": c["accent"]}),
        ("listitem.drop-after", {"border-bottom-color": c["accent"]}),
        ("listitem.drop-into", {"background-color": mix(c["surface"], c["accent"], .4)}),
        # Where a dragged cell of the Remote Control Editor would go (docs/features/remote-control-editor.md)
        (".remote-cell.drop-target", {"background-color": mix(c["surface"], c["accent"], .25)}),
        # What the settings window's search found (docs/features/settings-window.md), and where, in its results
        (".search-match", {"background-color": mix(c["surface"], c["accent"], .35)}),
        ("#settings-results .result-place", {"color": c["textMuted"], "font-size": f"{sizes['small']}dp"}),
        # The row of the arranger chain step or event that is playing (docs/features/arranger.md)
        (".arranger-row.current", {"decorator": skin("list-item-selected")}),
        # The chain steps selected, for Remove Selected
        (".arranger-row.selected", {"background-color": mix(c["surface"], c["accent"], .25)}),
        # The quick control slot QC Learn Mode assigns (docs/features/quick-controls.md)
        (".inspector-row.quick-control.selected", {"background-color": mix(c["surface"], c["accent"], .25)}),
        # The control of the cell that the Remote Control Editor's Learn mode assigns to
        # (docs/features/remote-control-editor.md)
        (".remote-inspector-section.selected, .remote-switch.selected",
         {"background-color": mix(c["surface"], c["accent"], .25)}),
        ("listview thead td.sorted", {"color": c["accent"]}),
        ("listview thead td .sort-arrow", {"decorator": skin("dropdown-arrow")}),
        # The line under a table's header and above its footer: the shared style sheet gives them their hairline width
        ("th", {"border-bottom-color": c["border"]}),
        ("tfoot td", {"border-top-color": c["border"]}),
        # Tabs
        ("tabset tabs", {"decorator": skin("tabbar")}),
        ("tabset tab", {"decorator": skin("tab-normal"), "color": c["textMuted"]}),
        ("tabset tab:hover", {"decorator": skin("tab-hover"), "color": c["text"]}),
        ("tabset tab:selected", {"decorator": skin("tab-active"), "color": c["text"]}),
        ("[tabbar=bottom] tabset tab:selected", {"decorator": skin("tab-active-bottom")}),
        # Buttons
        ("button", {"decorator": skin("button-normal"), "color": c["text"]}),
        ("button:hover", {"decorator": skin("button-hover")}),
        ("button:active", {"decorator": skin("button-pressed")}),
        ("button.checked", {"decorator": skin("button-checked")}),
        ("button.suspended", {"decorator": skin("button-normal"), "color": c["warning"]}),
        # Tap Tempo while taps go on (docs/features/tempo-track.md)
        ("button.tapping", {"decorator": skin("button-pressed")}),
        ("button:disabled", {"decorator": skin("button-disabled"), "color": c["textMuted"]}),
        ("button.primary", {"decorator": skin("button-primary-normal"), "color": on_accent}),
        ("button.primary:hover", {"decorator": skin("button-primary-hover")}),
        ("button.primary:active", {"decorator": skin("button-primary-pressed")}),
        ("button svg.icon", {"image-color": c["text"]}),
        ("button:disabled svg.icon", {"image-color": c["textMuted"]}),
        ("button.primary svg.icon", {"image-color": on_accent}),
        # Toggle buttons: mute, solo, record, monitor and those of no kind
        ("button.toggle", {"decorator": skin("toggle-off"), "color": c["textMuted"],
                           "font-size": f"{sizes['small']}dp", "font-weight": "600"}),
        ("button.toggle:hover", {"decorator": skin("toggle-hover"), "color": c["text"]}),
        # A checked toggle of no kind, such as the mixer strip's section switches; after button.toggle, which has the
        # same specificity as button.checked (#2070)
        ("button.toggle.checked",
         {"decorator": skin("toggle-on"), "color": on_fill(theme, toggle_fill(theme, "on"), c["text"])}),
    ]
    for kind in ("mute", "solo", "record", "monitor"):
        rules.append((f"button.toggle.{kind}.checked",
                      {"decorator": skin(f"toggle-{kind}"), "color": on_fill(theme, toggle_fill(theme, kind), c["text"])}))
    # Listen is monitoring; solo defeat keeps the solo button off, in the solo color.
    rules.append(("button.toggle.listen.checked",
                  {"decorator": skin("toggle-monitor"), "color": on_fill(theme, toggle_fill(theme, "monitor"), c["text"])}))
    # The icons of checked toggles of no kind, such as Edit In-Place, and record and monitor buttons in their labels'
    # color, unless they are disabled
    rules.append(("button.toggle.checked:not(:disabled) svg.icon",
                  {"image-color": on_fill(theme, toggle_fill(theme, "on"), c["text"])}))
    for kind in ("record", "monitor"):
        rules.append((f"button.toggle.{kind}.checked:not(:disabled) svg.icon",
                      {"image-color": on_fill(theme, toggle_fill(theme, kind), c["text"])}))
    rules.append(("button.toggle.solo.defeated", {"decorator": skin("toggle-hover"), "color": c["accent"]}))
    # Write Automation (W, reference manual p. 871): enabled in the record color, writing in the mute's
    for state, kind in (("checked", "record"), ("writing", "mute")):
        label = on_fill(theme, toggle_fill(theme, kind), c["text"])
        rules.append((f"button.toggle.write.{state}, button.toggle.automation-write.{state}",
                      {"decorator": skin(f"toggle-{kind}"), "color": label}))
        rules.append((f"button.toggle.write.{state} svg.icon, button.toggle.automation-write.{state} svg.icon",
                      {"image-color": label}))
    # Writing only plugin parameters: the writing color inverted, on the off fill
    rules.append(("button.toggle.write.writing-plugin", {"decorator": skin("toggle-off"), "color": c["warning"]}))
    rules.append(("button.toggle.write.writing-plugin svg.icon", {"image-color": c["warning"]}))
    # Trim Automation: enabled in the mute button's fill
    trim_label = on_fill(theme, toggle_fill(theme, "mute"), c["text"])
    rules.append(("button.toggle.trim.checked", {"decorator": skin("toggle-mute"), "color": trim_label}))
    rules.append(("button.toggle.trim.checked svg.icon", {"image-color": trim_label}))
    rules += [
        # Text fields
        ("input.text, input.password, textarea", {"decorator": skin("field-normal"), "color": c["text"]}),
        ("input.text:focus, input.password:focus, textarea:focus", {"decorator": skin("field-focus")}),
        ("input.text:disabled, input.password:disabled, textarea:disabled",
         {"decorator": skin("field-disabled"), "color": c["textMuted"]}),
        ("input.text selection, input.password selection, textarea selection",
         {"background-color": mix(c["surfaceRaised"], c["accent"], .45), "color": c["text"]}),
        # Drop-down lists: open or focused, hovered, normal
        ("select", {"decorator": skin("dropdown-normal"), "color": c["text"]}),
        ("select:hover", {"decorator": skin("dropdown-hover")}),
        ("select:focus", {"decorator": skin("dropdown-open")}),
        # A sample rate the audio device doesn't support (docs/features/project-setup.md, reference manual p. 129)
        ("select.unsupported", {"color": c["warning"]}),
        ("select:disabled", {"decorator": skin("field-disabled"), "color": c["textMuted"]}),
        ("select selectarrow, .dropdown-arrow", {"decorator": skin("dropdown-arrow")}),
        # Check boxes and radio buttons
        ("input.checkbox", {"decorator": skin("checkbox-off")}),
        ("input.checkbox:checked", {"decorator": skin("checkbox-on")}),
        ("input.checkbox.mixed", {"decorator": skin("checkbox-mixed")}),
        ("input.radio", {"decorator": skin("radio-off")}),
        ("input.radio:checked", {"decorator": skin("radio-on")}),
        ("input.checkbox:disabled, input.radio:disabled", {"opacity": "0.5"}),
        # Sliders and progress bars
        ("input.range slidertrack, progress, .slider-track", {"decorator": skin("slider-track")}),
        ("input.range sliderprogress, progress fill, .slider-fill", {"decorator": skin("slider-fill")}),
        ("input.range sliderbar, .slider-thumb", {"decorator": skin("slider-thumb")}),
        # Scroll bars
        ("scrollbarvertical slidertrack", {"decorator": skin("scrollbar-track-vertical")}),
        ("scrollbarvertical sliderbar", {"decorator": skin("scrollbar-thumb-vertical")}),
        ("scrollbarvertical sliderbar:hover, scrollbarvertical sliderbar:active",
         {"decorator": skin("scrollbar-thumb-vertical-hover")}),
        ("scrollbarhorizontal slidertrack", {"decorator": skin("scrollbar-track-horizontal")}),
        ("scrollbarhorizontal sliderbar", {"decorator": skin("scrollbar-thumb-horizontal")}),
        ("scrollbarhorizontal sliderbar:hover, scrollbarhorizontal sliderbar:active",
         {"decorator": skin("scrollbar-thumb-horizontal-hover")}),
        ("scrollbarcorner", {"background-color": mix(c["background"], c["surface"], .35)}),
        # Mixer and editor graphics
        (".knob", {"decorator": skin("knob-base")}),
        (".knob-pointer", {"decorator": skin("knob-pointer")}),
        (".fader", {"decorator": skin("fader-track")}),
        (".fader-cap", {"decorator": skin("fader-cap")}),
        (".meter", {"decorator": skin("meter-background")}),
        (".meter-fill", {"decorator": skin("meter-fill")}),
        (".meter-peak", {"decorator": skin("meter-peak")}),
        # A meter with an RMS level: the peak level dimmed under it
        ("meter[rms] .meter-level", {"opacity": "0.4"}),
        # The color handles of a scale in Metering - Appearance (#2024): the line of each, and the selected one. The
        # colors of the bars themselves are the user's, which code sets.
        (".meter-handle", {"background-color": c["textMuted"]}),
        (".meter-handle.selected", {"background-color": c["accent"]}),
        (".tree-toggle", {"decorator": skin("dropdown-arrow")}),
        # Widgets whose parts have the skins: the focus ring around them
        ("knob:focus-visible, fader:focus-visible, slider:focus-visible, input.range:focus-visible",
         {"decorator": skin("focus-ring")}),
        # The color picker: saturation left to right and value bottom to top over the field's hue, which code sets,
        # and the hues top to bottom
        ("colorpicker .color-field",
         {"decorator": "linear-gradient(to bottom, #00000000, #000000), linear-gradient(to right, #ffffff, #ffffff00)"}),
        ("colorpicker .color-hue",
         {"decorator": "linear-gradient(to bottom, #ff0000, #ffff00, #00ff00, #00ffff, #0000ff, #ff00ff, #ff0000)"}),
        ("colorpicker .color-field-thumb, colorpicker .color-hue-thumb", {"decorator": skin("slider-thumb")}),
        # The color of a new color set replacing a missing one, under the mouse (docs/features/colors.md)
        (".color-swatch.replacement", {"border-width": f"{widths['focus']}dp", "border-color": c["text"]}),
        (".splitter-grip-vertical", {"decorator": skin("splitter-grip-vertical")}),
        (".splitter-grip-horizontal", {"decorator": skin("splitter-grip-horizontal")}),
        # Canvas elements (docs/features/canvas.md): events and notes, waveforms, automation curves and rulers
        ("event-lanes", {"color": mix(c["surfaceRaised"], c["accent"], .35), "stroke-color": c["accent"],
                         "stroke-width": f"{widths['hairline']}dp"}),
        ("waveform", {"color": c["accent"]}),
        ("event-names", {"color": c["text"], "font-size": f"{sizes['small']}dp"}),
        ("part-contents", {"color": c["text"], "stroke-color": c["textMuted"],
                           "stroke-width": f"{widths['hairline']}dp"}),
        ("curve", {"stroke-color": c["accent2"], "stroke-width": f"{widths['focus']}dp"}),
        # A fade display that takes no edits, as the crossfade editor's equal power mode has it (docs/features/
        # widgets.md), in the muted color.
        ("fadedisplay[disabled] curve", {"color": c["textMuted"], "stroke-color": c["textMuted"]}),
        # The crossfade display: the area where the two events overlap, and the event fading in in a second color
        ("crossfadedisplay .area", {"background-color": mix(c["surface"], c["accent"], .18)}),
        ("crossfadedisplay waveform.in", {"color": mix(c["accent"], c["text"], .45)}),
        ("ruler", {"color": c["textMuted"], "stroke-color": c["border"], "stroke-width": f"{widths['hairline']}dp",
                   "font-size": f"{sizes['small']}dp"}),
        # The event display (docs/features/event-display.md): overview line, ruler, lanes and cursors
        (".event-display", {"background-color": c["background"]}),
        # Events in their colors (#1312): the lanes' events, muted and selected ones and folder data blocks, off the
        # lanes' edges in the default theme; the events tinted, their waveforms in their colors.
        (".event-display event-lanes.events, .event-display event-lanes.muted-events, "
         ".event-display event-lanes.selected-events, .event-display event-lanes.folder-data, "
         ".event-display .marker-events, .event-display fade-lines",
         {"event-inset": event_look["inset"]}),
        (".event-display event-lanes.events", event_look["lanes"]),
        (".event-display .waveforms waveform", {"own-color-tint": event_look["tint"], "event-inset": event_look["inset"]}),
        # Names of events and MIDI parts' contents (#1313), off the lanes' edges as the events are
        (".event-display event-names, .event-display part-contents", {"event-inset": event_look["inset"]}),
        # Muted events' and parts' names and notes dimmed as their bodies are (#1830).
        (".event-display event-names.muted-events", {"color": mix(c["textMuted"], c["surface"], .35)}),
        (".event-display part-contents.muted-events", {"color": mix(c["textMuted"], c["surface"], .35),
                                                       "stroke-color": mix(c["textMuted"], c["surface"], .35)}),
        (".event-display .overview", {"background-color": c["surface"]}),
        (".event-display .overview event-lanes", {"color": mix(c["surface"], c["accent"], .45),
                                                  "stroke-color": "transparent"}),
        (".event-display .overview-view", {"border-width": f"{widths['hairline']}dp", "border-color": c["accent"],
                                           "background-color": c["accent"] + "26"}),
        # Parts and events (docs/features/parts-and-events.md): muted ones greyed out, selected ones lit, over the rest
        (".event-display event-lanes.muted-events", {"color": mix(c["surface"], c["textMuted"], .25),
                                                     "stroke-color": mix(c["background"], c["textMuted"], .5)}),
        (".event-display event-lanes.selected-events", event_look["selected"]),
        # Highlight Borders of Selected Events (reference manual p. 1604, #1313): a wider outline in a signal color
        (".event-display.highlight-selected-borders event-lanes.selected-events",
         {"stroke-color": c["danger"], "stroke-width": f"{widths['focus']}dp"}),
        # Fades (docs/features/fades.md): fade lines over the waveforms, and the selected events' fade handles
        (".event-display fade-lines", {"color": c["text"], "stroke-color": c["text"],
                                       "stroke-width": f"{widths['hairline']}dp"}),
        # Folder tracks (docs/features/folder-tracks.md): the data blocks of the events of the tracks inside them
        (".event-display event-lanes.folder-data", {"color": mix(c["surface"], c["accent"], .3),
                                                    "stroke-color": "transparent"}),
        (".event-display ruler", {"background-color": c["surface"]}),
        (".event-display .project-cursor, .se-cursor, .se-overview-cursor, .list-editor .project-cursor, "
         ".key-editor .project-cursor, .audio-part-editor .project-cursor",
         {"background-color": c["text"]}),
        # The punch points' handles in the ruler, in the record color (reference manual p. 319)
        (".event-display .punch-handle", {"background-color": c["danger"]}),
        # The locators (reference manual pp. 313-315): the range in the ruler and behind the events, and the handles;
        # in the accent color while cycle mode is on, in the warning color with the right locator before the left one
        *[rule for state, color in (("", c["textMuted"]), (".cycle", c["accent"]),
                                    (".reversed", mix(c["surface"], c["warning"], .6)),
                                    (".cycle.reversed", c["warning"]))
          for rule in ((f".event-display .locator-range{state}", {"background-color": color + "59"}),
                       (f".event-display .locator-area{state}", {"background-color": color + "1f"}),
                       (f".event-display .locator-handle{state}", {"border-color": color}))],
        # The chord pads' step input cursor and its handle in the ruler, in blue (reference manual p. 1369)
        (".event-display .step-input-cursor, .event-display .step-input-handle", {"background-color": c["accent"]}),
        (".event-display .cross-hair-vertical, .event-display .cross-hair-horizontal",
         {"background-color": mix(c["background"], c["textMuted"], .5)}),
        # The quantize panel's cutting positions (reference manual p. 378): where Slice would cut
        (".event-display .cutting-position", {"background-color": c["accent"]}),
        # The selected audio event's hitpoints in the project window (docs/features/hitpoints.md, reference manual
        # p. 636): lines with a handle at the top of the event's lane
        (".event-display .hitpoint-line, .event-display .hitpoint-handle", {"background-color": c["accent"]}),
        # Grid lines behind the events (docs/features/snap.md, reference manual p. 109), and audio events' snap points
        # (p. 105)
        (".event-display event-lanes.grid-lines", {"color": mix(c["background"], c["textMuted"], .25),
                                                   "stroke-color": "transparent"}),
        # Grid lines on metronome clicks, brighter the stronger the click's accent (reference manual p. 320)
        *[(f".event-display event-lanes.grid-accents.accent-{accent}",
           {"color": mix(c["background"], c["textMuted"], amount), "stroke-color": "transparent"})
          for accent, amount in ((1, .8), (2, .55), (3, .42), (4, .33))],
        (".event-display event-lanes.snap-points", {"color": c["accent2"], "stroke-color": "transparent"}),
        # Markers (docs/features/markers.md): lines behind the events, marker events and labels on marker tracks
        (".event-display .marker-lines", {"stroke-color": mix(c["background"], c["accent2"], .5),
                                          "stroke-width": f"{widths['hairline']}dp"}),
        (".event-display .marker-events", {"color": c["accent2"] + "40", "stroke-color": c["accent2"],
                                           "stroke-width": f"{widths['hairline']}dp"}),
        (".event-display .marker-label", {"color": c["textMuted"], "font-size": f"{sizes['small']}dp"}),
        (".event-display .marker-label.active", {"color": c["text"]}),
        (".event-display .marker-label.selected", {"color": c["background"], "background-color": c["accent2"]}),
        # The tempo track (docs/features/tempo-track.md): the tempo curve, muted in fixed tempo mode under the line of
        # the fixed tempo, its points and the rectangle that selects them in the tempo track editor
        (".tempo-curve .tempo-line", {"stroke-color": c["accent"], "stroke-width": f"{widths['focus']}dp"}),
        (".tempo-curve.inactive .tempo-line", {"stroke-color": c["textMuted"]}),
        (".tempo-curve .tempo-line.fixed-tempo", {"stroke-color": c["accent"]}),
        (".tempo-curve .tempo-point", {"background-color": c["accent"]}),
        (".tempo-curve.inactive .tempo-point", {"background-color": c["textMuted"]}),
        (".tempo-curve .tempo-point.selected", {"background-color": c["text"]}),
        (".tempo-editor .tempo-scale-label", {"color": c["textMuted"], "font-size": f"{sizes['small']}dp"}),
        (".tempo-editor .tool-rectangle", {"border-width": f"{widths['hairline']}dp", "border-color": c["accent"],
                                           "background-color": c["accent"] + "1a"}),
        # The signature track (docs/features/signature-track.md): a time signature event at the start of its bar
        (".signature-row .signature-event", {"color": c["text"], "font-size": f"{sizes['small']}dp",
                                             "border-left-width": f"{widths['hairline']}dp",
                                             "border-left-color": c["accent2"]}),
        (".signature-row .signature-event.selected", {"color": c["background"], "background-color": c["accent2"]}),
        # Show Click Patterns (reference manual p. 163): an event's clicks, a muted one dim, and its plus sign
        (".signature-row .click", {"background-color": c["accent2"]}),
        (".signature-row .click.accent-0", {"background-color": c["textMuted"]}),
        (".signature-row .click-pattern-open", {"color": c["accent2"]}),
        (".signature-row .click-pattern-open:hover", {"color": c["text"]}),
        # The bars in the signature track's background (reference manual p. 163)
        (".signature-row .signature-bar", {"border-left-width": f"{widths['hairline']}dp",
                                           "border-left-color": c["border"]}),
        # The transpose track (docs/features/transpose.md): a transpose event's value from its position on
        (".transpose-row .transpose-event", {"color": c["text"], "font-size": f"{sizes['small']}dp",
                                             "border-left-width": f"{widths['hairline']}dp",
                                             "border-left-color": c["accent"]}),
        # The chord track (docs/features/chord-track.md): a chord event's chord from its position on
        (".chord-row .chord-event", {"color": c["text"], "font-size": f"{sizes['small']}dp",
                                     "border-left-width": f"{widths['hairline']}dp",
                                     "border-left-color": c["accent2"]}),
        # Chord events made from audio have a mark on their right (reference manual p. 1343); scale events
        (".chord-row .chord-event.detected", {"border-right-width": f"{widths['hairline'] * 3}dp",
                                              "border-right-color": c["warning"]}),
        (".scale-row .scale-event", {"color": c["textMuted"], "font-size": f"{sizes['small']}dp",
                                     "border-left-width": f"{widths['hairline']}dp",
                                     "border-left-color": c["accent"]}),
        # The arranger track (docs/features/arranger.md): an arranger event over its section, with its name
        (".arranger-lane-row .arranger-lane-event", {"color": c["text"], "font-size": f"{sizes['small']}dp",
                                                     "background-color": c["accent"] + "40",
                                                     "border-width": f"{widths['hairline']}dp",
                                                     "border-color": c["accent"]}),
        # and the one being drawn as an outline only, unlike the events the engine has (#1696)
        (".arranger-lane-row .arranger-lane-event.drawing", {"background-color": "transparent"}),
        # and a selected one with the selection's color
        (".arranger-lane-row .arranger-lane-event.selected", {"background-color": c["accent2"] + "80",
                                                              "border-color": c["text"]}),
        # The chord pads (docs/features/chord-pads.md): pads with their chord, degree and remote key, the selected,
        # triggered, locked and reference pads, the adaptive voicing reference indicator (a square in the reference
        # frame's color) and the adaptive voicing indicator (a dot), and the chord assistant's suggestions by how well
        # they fit
        (".chord-pad", {"color": c["text"], "background-color": c["surfaceRaised"],
                        "border-width": f"{widths['hairline']}dp", "border-color": c["border"],
                        "border-radius": f"{theme['radii']['small']}dp"}),
        (".chord-pad.unassigned", {"color": c["textMuted"], "background-color": c["surface"]}),
        (".chord-pad .chord-pad-degree, .chord-pad .chord-pad-key", {"color": c["textMuted"],
                                                                      "font-size": f"{sizes['small']}dp"}),
        (".chord-pad.reference", {"border-color": c["warning"]}),
        (".chord-pad .chord-pad-reference", {"background-color": c["warning"]}),
        (".chord-pad.selected", {"border-color": c["text"]}),
        (".chord-pad.locked .chord-pad-key", {"color": c["accent2"]}),
        (".chord-pad .chord-pad-adaptive", {"background-color": c["accent"],
                                            "border-radius": f"{theme['radii']['round']}dp"}),
        (".chord-pad.triggered", {"background-color": mix(c["surfaceRaised"], c["accent"], .45)}),
        # Assign from MIDI Input's pad in red, a chord's drop location in green, the List assistant's colors along the
        # bottom, the voicing indicator, the pads on black keys, and the zone's keyboard: played notes, the remote range
        # in blue, the section keys in brown, the chord modifiers' keys in green and the hovered pad's key (reference
        # manual pp. 1353-1355)
        (".chord-pad.listening", {"border-color": c["danger"]}),
        (".chord-pad.drop-target", {"border-color": c["success"]}),
        (".chord-pad.level-0", {"border-bottom-color": c["success"]}),
        (".chord-pad.level-1", {"border-bottom-color": c["warning"]}),
        (".chord-pad.level-2", {"border-bottom-color": c["danger"]}),
        (".chord-pad .chord-pad-voicing", {"color": c["textMuted"], "font-size": f"{sizes['small']}dp"}),
        (".chord-pad .chord-pad-progress", {"background-color": c["accent"]}),
        (".chord-pad.black-key", {"background-color": mix(c["surfaceRaised"], c["background"], .6)}),
        (".chord-pads-key.white", {"background-color": c["text"], "border-width": f"{widths['hairline']}dp",
                                   "border-color": c["border"]}),
        (".chord-pads-key.black", {"background-color": c["background"]}),
        (".chord-pads-key.remote", {"background-color": mix(c["text"], c["accent"], .5)}),
        (".chord-pads-key.black.remote", {"background-color": mix(c["background"], c["accent"], .6)}),
        # What the engine takes a key as wins over the remote range, on black keys too (#1447).
        (".chord-pads-key.section, .chord-pads-key.black.section",
         {"background-color": mix(c["warning"], c["background"], .45)}),
        (".chord-pads-key.modifier, .chord-pads-key.black.modifier", {"background-color": c["success"]}),
        (".chord-pads-key.hover, .chord-pads-key.black.hover", {"background-color": c["warning"]}),
        (".chord-pads-key.played, .chord-pads-key.black.played", {"background-color": c["accent2"]}),
        (".chord-proximity-reference", {"color": c["accent"]}),
        (".chord-suggestion.recent .chord-suggestion-chord", {"font-weight": "bold"}),
        (".chord-suggestion", {"color": c["text"], "border-left-width": f"{widths['focus']}dp",
                               "border-left-color": c["border"]}),
        (".chord-suggestion.level-0", {"border-left-color": c["success"]}),
        (".chord-suggestion.level-1", {"border-left-color": c["warning"]}),
        (".chord-suggestion.level-2", {"border-left-color": c["danger"]}),
        (".chord-suggestion.in-key", {"border-left-color": c["accent"]}),
        (".chord-suggestion .chord-suggestion-degree, .chord-pads-hint", {"color": c["textMuted"],
                                                                           "font-size": f"{sizes['small']}dp"}),
        # The tools (docs/features/tools.md): the selection range and the rectangle a tool drags
        (".event-display .range-selection", {"border-width": f"{widths['hairline']}dp", "border-color": c["text"],
                                             "background-color": c["text"] + "33"}),
        # The volume handle at the top of the selection range (docs/features/volume-curves.md, reference manual
        # p. 402)
        (".event-display .range-selection .range-volume", {"background-color": c["accent"]}),
        (".event-display .tool-rectangle", {"border-width": f"{widths['hairline']}dp", "border-color": c["accent"],
                                            "background-color": c["accent"] + "1a"}),
        # The list editor's event display (docs/features/list-editor.md): the selection rectangle the object selection
        # tool drags there, and the trim tool's line
        (".list-editor-rows .tool-rectangle", {"border-width": f"{widths['hairline']}dp", "border-color": c["accent"],
                                               "background-color": c["accent"] + "1a"}),
        (".list-editor-rows .list-editor-trim-line", {"height": f"{widths['hairline']}dp",
                                                      "background-color": c["accent"]}),
        # The track list (docs/features/track-list.md): rows beside the lanes, disabled tracks dimmed, and the line
        # where dragged tracks go
        (".track-list", {"background-color": c["surface"]}),
        (".track-list listitem", {"border-bottom-width": f"{widths['hairline']}dp",
                                  "border-bottom-color": c["border"]}),
        (".track-list listitem.disabled", {"color": c["textMuted"]}),
        (".track-list listitem.frozen", {"color": c["textMuted"]}),
        (".track-list listitem.rendering .track-name", {"font-style": "italic"}),
        (".track-list .drop-line", {"background-color": c["accent"]}),
        (".track-list .track-controls input.current-tempo, .track-list .track-controls select.tempo-type",
         {"font-size": f"{sizes['small']}dp"}),
        # Automation tracks (docs/features/automation-tracks.md): their rows and lanes below their track's, the
        # curve with its points, grayed out while it doesn't read, the static value line and the automation event
        # editor around selected points
        (".track-list .automation-rows", {"background-color": mix(c["surface"], c["background"], .5)}),
        (".track-list .automation-row", {"border-top-width": f"{widths['hairline']}dp",
                                         "border-top-color": c["border"]}),
        (".track-list .automation-row.selected", {"decorator": skin("list-item-selected")}),
        # An automation track that is written turns red, with its curve (reference manual p. 872, #2461)
        (".track-list .automation-row.writing", {"background-color": c["danger"] + "40"}),
        (".event-display .automation-lane.writing", {"background-color": c["danger"] + "26"}),
        (".event-display .automation-lane.writing .automation-curve, .event-display .automation-lane.writing .trim-curve",
         {"stroke-color": c["danger"]}),
        (".event-display .automation-lane", {"background-color": c["surface"] + "80",
                                             "border-top-width": f"{widths['hairline']}dp",
                                             "border-top-color": c["border"]}),
        (".event-display .automation-curve", {"color": c["text"], "stroke-color": c["accent2"]}),
        # A lane with a trim curve kept apart (reference manual p. 888): its curve lighter, the trimmed one darker
        (".event-display .automation-lane.trimmed .automation-curve", {"stroke-color": c["accent2"] + "66"}),
        (".event-display .trimmed-curve", {"stroke-color": c["accent2"]}),
        (".event-display .automation-lane.off .automation-curve", {"color": c["textMuted"],
                                                                   "stroke-color": c["textMuted"]}),
        (".event-display .automation-lane.off .trimmed-curve", {"stroke-color": c["textMuted"]}),
        (".event-display .automation-lane.off.trimmed .automation-curve", {"stroke-color": c["textMuted"] + "66"}),
        # The trim curve that the tools edit while Trim is on (p. 888), over the curve it trims
        (".event-display .trim-curve", {"color": c["text"], "stroke-color": c["warning"]}),
        (".event-display .automation-lane.off .trim-curve", {"color": c["textMuted"],
                                                             "stroke-color": c["textMuted"]}),
        (".event-display .static-value", {"stroke-color": c["text"], "stroke-width": f"{widths['hairline']}dp"}),
        # The curve a channel plays through the VCA faders that control it (docs/features/link-groups.md)
        (".event-display .combined-curve", {"stroke-color": c["accent"], "stroke-width": f"{widths['hairline']}dp"}),
        (".event-display .automation-editor", {"border-width": f"{widths['hairline']}dp",
                                               "border-color": c["accent2"],
                                               "background-color": c["accent2"] + "1a"}),
        (".event-display .automation-scale", {"background-color": c["accent2"]}),
        (".event-display .volume-curve-editor", {"border-width": f"{widths['hairline']}dp",
                                                  "border-color": c["accent2"],
                                                  "background-color": c["accent2"] + "1a"}),
        # The mixer (docs/features/mixer-window.md): a line between the channel strips, and a channel's name on its
        # track's color, which code sets as user data and can be any color: white text over it, or black text over a
        # bright one, which gives every color at least WCAG's 4.5:1
        (".mixer-channel", {"border-right-width": f"{widths['hairline']}dp", "border-right-color": c["border"]}),
        # A selected channel's strip lit (reference manual p. 496), and the green line where a drag of channels drops
        (".mixer-channel.selected", {"background-color": mix(c["surfaceRaised"], c["accent"], .16),
                                     "border-right-color": c["accent"]}),
        (".mixer-drop-line", {"background-color": c["success"]}),
        (".mixer-channel-name.colored", {"color": "#ffffff", "border-radius": f"{theme['radii']['small']}dp"}),
        (".mixer-channel-name.colored.bright", {"color": "#000000"}),
        # An input or output channel's clipping indicator (reference manual p. 468): dark, red once it clipped. Unlit
        # it takes the border's color, or that dimmed toward the background where the border stands out from the
        # background more than the red does (high contrast's white), so that the unlit indicator never looks lit
        (".mixer-clip, .track-clip", {"background-color": c["border"] if abs(luminance(c["border"]) - luminance(c["background"]))
                         < abs(luminance(c["danger"]) - luminance(c["background"]))
                         else mix(c["border"], c["background"], .75)}),
        (".mixer-clip.clipped, .track-clip.clipped", {"background-color": c["danger"]}),
        # The strip modules' gain reduction bars, and the equalizer's curve display (docs/features/widgets.md): what
        # sounds in the accent, a bypassed equalizer's curve and points in the muted color
        (".mixer-reduction", {"background-color": c["background"]}),
        (".mixer-reduction-bar", {"background-color": c["warning"]}),
        ("eqdisplay", {"background-color": c["background"], "border-radius": f"{theme['radii']['small']}dp"}),
        ("eqdisplay curve.grid", {"stroke-color": c["border"], "stroke-width": f"{widths['hairline']}dp"}),
        ("eqdisplay curve.line", {"stroke-color": c["accent"]}),
        ("eqdisplay curve.bypassed", {"stroke-color": c["textMuted"], "stroke-width": f"{widths['hairline']}dp"}),
        ("eqdisplay .eq-point", {"color": c["background"], "background-color": c["accent2"], "border-radius": "6dp",
                                 "font-size": f"{sizes['tiny']}dp"}),
        ("eqdisplay .eq-point:hover", {"background-color": c["text"]}),
        ("eqdisplay .eq-point.bypassed", {"background-color": c["textMuted"]}),
        ("eqdisplay .eq-frequency, eqdisplay .eq-gain", {"color": c["textMuted"], "font-size": f"{sizes['micro']}dp"}),
        # The panner's views (#188, docs/features/surround.md): the room's outline in the border color, the overview
        # lines and the position a source outside the room plays at in the muted color, the position handle in the
        # accent, a stereo source's sides in the warning and danger colors, and the speaker buttons lit by their
        # state (p. 829): soloed in the accent, muted in the warning, disabled muted
        ("panner", {"background-color": c["background"], "border-radius": f"{theme['radii']['small']}dp"}),
        ("panner curve.panner-room", {"stroke-color": c["border"], "stroke-width": f"{widths['hairline']}dp"}),
        ("panner curve.panner-overview-lines", {"stroke-color": c["textMuted"], "stroke-width": f"{widths['hairline']}dp"}),
        ("panner .panner-handle", {"background-color": c["accent"]}),
        ("panner .panner-side.left", {"background-color": c["warning"]}),
        ("panner .panner-side.right", {"background-color": c["danger"]}),
        ("panner .panner-effective", {"background-color": c["textMuted"]}),
        ("panner .panner-speaker", {"color": c["text"], "background-color": c["surfaceRaised"],
                                    "border-width": f"{widths['hairline']}dp", "border-color": c["border"],
                                    "border-radius": f"{theme['radii']['small']}dp",
                                    "font-size": f"{sizes['micro']}dp"}),
        ("panner .panner-speaker.solo", {"color": c["background"], "background-color": c["accent"],
                                         "border-color": c["accent"]}),
        ("panner .panner-speaker.muted", {"color": c["background"], "background-color": c["warning"],
                                          "border-color": c["warning"]}),
        ("panner .panner-speaker.disabled", {"color": c["textMuted"], "background-color": c["surfaceRaised"],
                                             "border-color": c["border"], "opacity": ".6"}),
        # The speaker zones of the Object Mode (p. 854): small squares around the room, active ones in the accent.
        ("panner .panner-zone", {"background-color": c["surfaceRaised"], "border-color": c["border"],
                                 "border-radius": f"{theme['radii']['small']}dp"}),
        ("panner .panner-zone.active", {"background-color": c["accent"], "border-color": c["accent"]}),
        # The faders' and the meter scales' marks, small enough that each fits between its neighbors
        (".mixer-fader-scale span, .mixer-meter-scale span, .meter-display .meter-scale span",
         {"font-size": f"{sizes['micro']}dp"}),
        # The MIDI editors (docs/features/midi-editors.md): parts outside the part editing mode dimmed, the active part
        # and track lit, and the Visibility tab's checks: a check mark, or a rectangle while some parts show
        (".midi-editor .editor-part, .in-place-editor .editor-part",
         {"color": c["textMuted"], "border-width": f"{widths['hairline']}dp", "border-color": c["border"],
          "background-color": mix(c["surface"], c["surfaceRaised"], .5)}),
        (".midi-editor .editor-part.editable, .in-place-editor .editor-part.editable", {"color": c["text"]}),
        (".midi-editor .editor-part.active, .in-place-editor .editor-part.active, .editor-visibility-track.active",
         {"color": c["accent"]}),
        (".editor-visibility-check", {"decorator": skin("checkbox-off")}),
        (".editor-visibility-check.checked", {"decorator": skin("checkbox-on")}),
        (".editor-visibility-check.partial", {"decorator": skin("checkbox-mixed")}),
        # Tracks that can't show in the editor, hidden in the project window or holding locked events, dimmed
        (".editor-visibility-track.unavailable", {"color": c["textMuted"]}),
        # The key editor (docs/features/key-editor.md): the keyboard's white and black keys, the key at the mouse's
        # pitch in the note display highlighted, the keys of selected notes lit, the grid's rows of black keys darker,
        # the notes, selected ones in the second accent, those outside the part editing mode dimmed, the note being
        # drawn with its velocity, and the step input cursor
        (".key-editor-key", {"background-color": mix(c["surfaceRaised"], ivory, .8), "color": ebony,
                             "border-bottom-width": f"{widths['hairline']}px",
                             "border-bottom-color": c["textMuted"], "font-size": f"{sizes['micro']}dp"}),
        (".key-editor-key.black", {"background-color": ebony, "color": ivory, "border-bottom-color": ebony}),
        (".key-editor-key.mouse-pitch",
         {"background-color": mix(mix(c["surfaceRaised"], ivory, .8), c["accent"], .45)}),
        (".key-editor-key.black.mouse-pitch", {"background-color": mix(ebony, c["accent"], .45)}),
        (".key-editor-key.selected", {"background-color": c["accent"]}),
        (".key-editor-key.black.selected", {"background-color": c["accent"], "border-bottom-color": c["accent"]}),
        (".key-editor-grid", {"background-color": c["surface"]}),
        (".key-editor-row", {"border-bottom-width": f"{widths['hairline']}px",
                             "border-bottom-color": mix(c["surface"], c["border"], .5)}),
        (".key-editor-row.black", {"background-color": mix(c["background"], c["surface"], .5)}),
        (".key-note", {"background-color": mix(c["surfaceRaised"], c["accent"], .6),
                       "border-width": f"{widths['hairline']}px", "border-color": c["accent"]}),
        # Show Part Borders grays out the other parts' notes (reference manual p. 1143), but not the selected ones
        (".key-note.other-part", {"background-color": mix(c["surface"], c["textMuted"], .3),
                                  "border-color": c["textMuted"]}),
        (".key-note.selected", {"background-color": c["accent2"], "border-color": c["text"]}),
        (".key-note.inactive", {"background-color": mix(c["surface"], c["textMuted"], .3),
                                "border-color": c["textMuted"]}),
        (".key-note.drawing", {"background-color": c["accent"] + "66"}),
        # Muted notes are dimmed (reference manual p. 1139).
        (".key-note.muted", {"background-color": mix(c["surfaceRaised"], c["textMuted"], .55),
                             "border-color": c["textMuted"]}),
        (".key-note.muted.selected", {"background-color": mix(c["accent2"], c["textMuted"], .65)}),
        (".key-note-lyric", {"color": c["text"], "font-size": f"{sizes['micro']}dp"}),
        (".key-editor-velocity", {"color": c["text"], "font-size": f"{sizes['micro']}dp"}),
        (".key-editor-grid .tool-rectangle", {"border-width": f"{widths['hairline']}dp", "border-color": c["accent"],
                                              "background-color": c["accent"] + "1a"}),
        (".key-editor-grid .key-editor-range", {"border-width": f"{widths['hairline']}dp", "border-color": c["accent"],
                                                 "background-color": c["accent"] + "1a"}),
        (".key-editor-trim-line", {"height": f"{widths['hairline']}dp", "background-color": c["accent"]}),
        (".key-editor-step-cursor", {"background-color": c["accent"]}),
        # Marker lines behind the notes and across the controller lanes (docs/features/key-editor.md): the project
        # window's color
        (".key-editor-marker-line, .lane-marker-line", {"width": f"{widths['hairline']}dp",
                                                        "background-color": mix(c["background"], c["accent2"], .5)}),
        # The lines of bars, beats and the grid in the note display and the lanes, each kind fainter than the one before
        *[(f".editor-grid .grid-{kind}", {"color": mix(c["surface"], c["textMuted"], amount),
                                          "stroke-color": "transparent"})
          for kind, amount in (("bars", .6), ("beats", .32), ("steps", .16))],
        # The lines on metronome clicks, brighter the stronger the click's accent (reference manual p. 320)
        *[(f".editor-grid .grid-accents.accent-{accent}",
           {"color": mix(c["surface"], c["textMuted"], amount), "stroke-color": "transparent"})
          for accent, amount in ((1, .95), (2, .85), (3, .75), (4, .65))],
        # The ruler's locators (reference manual pp. 313-315) and their range across the note display: muted, in the
        # accent while cycle mode is on, and in the record color while the right one is before the left one
        (".key-editor-ruler ruler", {"background-color": c["surface"]}),
        *[(f".ruler-locator{state}", {"background-color": color}) for state, color in locator_looks],
        *[(f".ruler-locator-range{state}, .key-editor-locators{state}", {"background-color": color + alpha})
          for (state, color), alpha in zip(locator_looks, ("40", "4d", "4d"))],
        # Show Part Borders: the active part's borders, and the time outside it dimmed
        (".part-border", {"color": c["background"], "background-color": c["accent"],
                          "font-size": f"{sizes['micro']}dp"}),
        (".part-border-line", {"width": f"{widths['hairline']}dp", "background-color": c["accent"]}),
        (".part-outside", {"background-color": c["background"] + "99"}),
        # Per-note expression (docs/features/note-expression.md): its steps as lines over the notes and in the
        # expression editor, which lies over the note display. A line is the step's background, so that an
        # expression's Parameter Color, which code sets as its background-color, replaces the theme's (#2120)
        (".key-expression-step", {"height": f"{widths['hairline']}px", "background-color": c["text"]}),
        (".key-expression-type", {"font-size": f"{sizes['tiny']}dp"}),
        (".key-expression-editor", {"background-color": c["surfaceRaised"],
                                    "border-width": f"{widths['hairline']}px", "border-color": c["accent"]}),
        (".key-expression-editor .key-expression-step", {"background-color": c["accent2"]}),
        # The in-place editor (docs/features/in-place-editor.md): opaque over its track's events, a line below it
        (".in-place-editor", {"background-color": c["background"], "border-bottom-width": f"{widths['hairline']}px",
                              "border-bottom-color": c["border"]}),
        # The drum editor's sound list (docs/features/drum-editor.md): rows like a list, the sounds of selected
        # notes lit
        (".key-editor-key.drum-sound", {"background-color": c["surfaceRaised"], "color": c["text"],
                                       "font-size": f"{sizes['extraSmall']}dp"}),
        (".key-editor-key.drum-sound.selected", {"background-color": c["accent"], "color": c["background"]}),
        # the row a dragged sound is dropped on
        (".key-editor-key.drum-sound.drop-target", {"background-color": c["accent2"], "color": c["background"]}),
        (".drum-sound-mute", {"font-size": f"{sizes['tiny']}dp"}),
        ("select.drum-sound-field", {"font-size": f"{sizes['tiny']}dp"}),
        # The controller lanes (docs/features/controller-lanes.md): the lanes' areas like the note display, a line
        # between lanes, the bars, steps and ramp lines in the notes' colors, selected ones in the second accent,
        # those outside the part editing mode dimmed
        (".controller-lane-type", {"font-size": f"{sizes['micro']}dp"}),
        (".controller-lane-value", {"font-size": f"{sizes['micro']}dp"}),
        (".controller-lane-area", {"background-color": c["surface"], "border-bottom-width": f"{widths['hairline']}px",
                                   "border-bottom-color": c["border"]}),
        (".controller-bar, .controller-step, .controller-ramp",
         {"background-color": mix(c["surfaceRaised"], c["accent"], .6)}),
        (".controller-bar.selected, .controller-step.selected, .controller-ramp.selected",
         {"background-color": c["accent2"]}),
        (".controller-bar.inactive, .controller-step.inactive, .controller-ramp.inactive",
         {"background-color": mix(c["surface"], c["textMuted"], .3)}),
        # The SysEx and Dynamics lanes' events are blocks that lie side by side, with a line between them
        (".controller-step.symbol", {"font-size": f"{sizes['micro']}dp", "border-left-width": f"{widths['hairline']}px",
                                     "border-left-color": c["border"]}),
        # The curve type handle between two controller events (#737, p. 1181), in the selected events' color
        (".controller-curve-handle", {"background-color": c["accent2"], "border-color": c["text"]}),
        # Muted controller events are dimmed as muted notes (#2454), also selected or outside the part editing mode
        (".controller-step.muted", {"background-color": mix(c["surfaceRaised"], c["textMuted"], .55)}),
        (".controller-step.muted.selected", {"background-color": mix(c["accent2"], c["textMuted"], .65)}),
        (".controller-step.muted.inactive", {"background-color": mix(c["surface"], c["textMuted"], .12)}),
        # Play probability and velocity variance bars are dashed (reference manual pp. 1169, 1171), in the same colors
        *[(", ".join(f".controller-lane[lane-kind={kind}] .controller-bar{state}"
                     for kind in ("probability", "velocityVariance")),
           {"background-color": "transparent",
            "decorator": f"repeating-linear-gradient(to top, {color} 0dp, {color} 3dp, {color}00 3dp, {color}00 5dp)"})
          for state, color in (("", mix(c["surfaceRaised"], c["accent"], .6)), (".selected", c["accent2"]),
                               (".inactive", mix(c["surface"], c["textMuted"], .3)))],
        # The Articulations lane (docs/features/articulation-maps.md): the articulations' names muted beside their
        # rows, a line under the sound slots lane, whose slots are raised unless the code gives them their slot's
        # color, directions lighter than the attributes, which have the notes' color, resets in the muted text color,
        # selected ones in the second accent, those outside the part editing mode dimmed
        (".articulation-name", {"color": c["textMuted"], "font-size": f"{sizes['micro']}dp"}),
        (".articulation-row.sound-slots", {"border-bottom-width": f"{widths['hairline']}px",
                                           "border-bottom-color": c["border"]}),
        (".sound-slot", {"background-color": c["surfaceRaised"], "color": c["text"],
                         "font-size": f"{sizes['micro']}dp"}),
        (".articulation-row.collapsed .articulation-item", {"font-size": f"{sizes['micro']}dp"}),
        # On a slot color of the user's, light or dark (#1498), the name is in the darker or the lighter of the text
        # and background colors
        (".sound-slot.light", {"color": ebony}),
        (".sound-slot.dark", {"color": ivory}),
        (".articulation-item.direction", {"background-color": mix(c["surfaceRaised"], c["accent"], .3)}),
        (".articulation-item.attribute", {"background-color": mix(c["surfaceRaised"], c["accent"], .6)}),
        (".articulation-item.reset", {"background-color": c["textMuted"]}),
        # Muted ones gray (#1684, p. 1289), under the selection's color
        (".articulation-item.muted", {"background-color": mix(c["surfaceRaised"], c["textMuted"], .55)}),
        (".articulation-item.selected", {"background-color": c["accent2"]}),
        (".articulation-item.inactive", {"background-color": mix(c["surface"], c["textMuted"], .3)}),
        # and selected or outside the part editing mode, muted ones still gray (#1799)
        (".articulation-item.muted.selected", {"background-color": mix(c["accent2"], c["textMuted"], .65)}),
        (".articulation-item.muted.inactive", {"background-color": mix(c["surface"], c["textMuted"], .12)}),
        # The lane with the keyboard focus (#1658, #1688, p. 100) framed in the accent, as the docking zones are
        (".controller-lane-frame", {"border-width": f"{widths['focus']}dp", "border-color": c["accent"]}),
        # The pitchbend lane's semitones grid (#737, pp. 1174-1175): a hairline at each semitone of the track's range,
        # the middle one stronger, toward the text, its value beside it muted; its Snap Pitchbend Events and Set up Grid
        # buttons beside the lane's name, the snap one lit while it is on
        (".semitone-line", {"height": f"{widths['hairline']}px", "background-color": mix(c["surface"], c["border"], .5)}),
        (".semitone-line.zero", {"background-color": mix(mix(c["surface"], c["border"], .5), c["text"], .35)}),
        (".semitone-label", {"color": c["textMuted"], "font-size": f"{sizes['micro']}dp"}),
        (".poly-pressure-pitch", {"font-size": f"{sizes['micro']}dp"}),
        (".pitchbend-control", {"font-size": f"{sizes['micro']}dp"}),
        (".pitchbend-control.on", {"background-color": c["accent"], "color": c["background"]}),
        # The selection rectangle on a lane and the controller event editor that opens over it (p. 1187), framed in
        # the accents, the rectangle filled faintly, its smart controls' handles in the second accent
        (".controller-range", {"border-width": f"{widths['hairline']}px", "border-color": c["accent"],
                               "background-color": c["accent"] + "1a"}),
        (".controller-event-editor", {"border-width": f"{widths['hairline']}px", "border-color": c["accent2"]}),
        (".smart-handle", {"background-color": c["accent2"]}),
        # The audio part editor (docs/features/audio-part-editor.md): lines between the lanes, the events, selected
        # ones in the second accent, and muted ones, those outside the part editing mode and those their part hides
        # entirely dimmed
        ("#audio-part-editor-window .ape-rectangle, #audio-part-editor-lower .ape-rectangle",
         {"border-width": f"{widths['hairline']}dp", "border-color": c["accent"],
          "background-color": c["accent"] + "1a"}),
        (".ape-display", {"background-color": c["surface"]}),
        (".ape-display fade-lines", {"color": c["text"], "stroke-color": c["text"],
                                     "stroke-width": f"{widths['hairline']}dp"}),
        (".ape-display .ape-range", {"border-width": f"{widths['hairline']}dp", "border-color": c["text"],
                                     "background-color": c["text"] + "33"}),
        (".ape-lane", {"border-bottom-width": f"{widths['hairline']}px",
                       "border-bottom-color": mix(c["surface"], c["border"], .5)}),
        (".ape-event", {"background-color": mix(c["surfaceRaised"], c["accent"], .3),
                        "border-width": f"{widths['hairline']}px", "border-color": c["accent"]}),
        (".ape-event.selected", {"background-color": mix(c["surfaceRaised"], c["accent2"], .5),
                                 "border-color": c["text"]}),
        (".ape-event.muted, .ape-event.inactive, .ape-event.outside, .audio-part-editor.part-borders .ape-event.other-part",
         {"background-color": mix(c["surface"], c["textMuted"], .3), "border-color": c["textMuted"]}),
        (".ape-part-border", {"color": c["accent"], "border-left-width": f"{widths['focus']}dp",
                              "border-left-color": c["accent"]}),
        (".ape-part-border[edge=end]", {"border-left-width": "0dp", "border-right-width": f"{widths['focus']}dp",
                                        "border-right-color": c["accent"]}),
        (".audio-part-editor .editor-part", {"color": c["textMuted"], "border-width": f"{widths['hairline']}dp",
                                             "border-color": c["border"],
                                             "background-color": mix(c["surface"], c["surfaceRaised"], .5)}),
        (".audio-part-editor .editor-part.editable", {"color": c["text"]}),
        (".audio-part-editor .editor-part.active", {"color": c["accent"]}),
        # The sample editor (docs/features/sample-editor.md): the overview with the event, the selection and what
        # the display shows, the display's audio outside the event shaded, the selection range, the region selected in
        # the list, the snap point, and the selected region's row
        (".se-overview, .se-display", {"background-color": c["surface"]}),
        (".se-overview-event", {"background-color": c["text"] + "1a"}),
        (".se-overview-selection, .se-selection, .sampler-selection", {"background-color": c["text"] + "33"}),
        (".se-overview-view", {"border-width": f"{widths['hairline']}dp", "border-color": c["accent"]}),
        (".se-overview-snap, .se-snap-point", {"background-color": c["accent2"]}),
        (".se-half-axis", {"background-color": c["textMuted"] + "66"}),
        (".se-draw-stroke, .se-volume-curve", {"color": c["accent2"], "stroke-color": c["accent2"],
                             "stroke-width": f"{widths['focus']}dp"}),
        (".se-outside", {"background-color": c["background"] + "99"}),
        (".se-region-shown", {"border-width": f"{widths['hairline']}dp", "border-color": c["accent2"],
                              "background-color": c["accent2"] + "1a"}),
        (".se-region.selected", {"background-color": mix(c["surface"], c["accent"], .4)}),
        (".se-region-handle", {"border-color": c["accent2"]}),
        # Its hitpoints (docs/features/hitpoints.md): lines with a handle, locked ones' handles lit, disabled ones dim
        (".se-hitpoint-line, .se-hitpoint-handle", {"background-color": c["accent"]}),
        (".se-hitpoint.locked .se-hitpoint-handle", {"background-color": c["accent2"]}),
        (".se-hitpoint.disabled .se-hitpoint-line, .se-hitpoint.disabled .se-hitpoint-handle",
         {"background-color": c["textMuted"] + "66"}),
        # Its warp markers (docs/features/warp.md)
        (".se-warp-marker-line, .se-warp-marker-handle", {"background-color": c["accent2"]}),
        # Its pitch segments (docs/features/pitch-editing.md): edited ones filled more, the selected ones framed
        (".se-pitch-segment", {"border-width": f"{widths['hairline']}dp", "border-color": c["accent"],
                               "background-color": mix(c["surface"], c["accent"], .3)}),
        (".se-pitch-segment.edited", {"background-color": mix(c["surface"], c["accent"], .6)}),
        (".se-pitch-segment.selected", {"border-width": f"{widths['focus']}dp", "border-color": c["text"]}),
        (".se-pitch-segment.dragged", {"background-color": c["accent"]}),
        # The controls shown while the mouse is over a segment: its ends, its split edge and its glue corners
        (".se-pitch-resize", {"background-color": c["accent2"]}),
        (".se-pitch-split", {"background-color": c["text"]}),
        (".se-pitch-glue", {"background-color": c["accent"]}),
        (".se-pitch-tilt", {"background-color": c["accent"]}),
        (".se-pitch-range", {"background-color": c["accent2"]}),
        (".se-pitch-anchor", {"background-color": c["text"]}),
        (".se-pitch-name", {"color": c["text"]}),
        (".se-pitch-curve", {"color": c["accent2"], "stroke-color": c["accent2"],
                             "stroke-width": f"{widths['focus']}dp"}),
        # The sampler panel (docs/features/sampler-track.md): the display with the audio outside the start and end
        # shaded, the loop, the start and end markers in the accent and the loop's in the second accent, the one
        # dragged lit, and the keyboard with the root key in the accent and the keys outside the key range dimmed
        (".sampler-display", {"background-color": c["surface"]}),
        (".sampler-outside", {"background-color": c["background"] + "99"}),
        (".sampler-loop", {"background-color": c["accent2"] + "1a"}),
        (".sampler-marker-line, .sampler-marker-flag", {"background-color": c["accent"]}),
        (".sampler-marker.loop .sampler-marker-line, .sampler-marker.loop .sampler-marker-flag",
         {"background-color": c["accent2"]}),
        (".sampler-marker.dragged .sampler-marker-line, .sampler-marker.dragged .sampler-marker-flag",
         {"background-color": c["text"]}),
        # Its manual slice markers, muted and the one dragged lit
        (".sampler-slice-line", {"background-color": c["textMuted"]}),
        (".sampler-slice.dragged .sampler-slice-line", {"background-color": c["text"]}),
        # Its envelope editors (pp. 722-727): the graph, the nodes as dots on stems, the sustain node in the second accent
        (".sampler-envelope-graph", {"background-color": c["surface"]}),
        (".sampler-node-stem", {"background-color": c["textMuted"]}),
        (".sampler-node-dot", {"background-color": c["accent"], "border-width": f"{widths['control']}dp",
                               "border-color": c["surface"]}),
        (".sampler-node.sustain .sampler-node-dot", {"background-color": c["accent2"]}),
        (".sampler-node.selected .sampler-node-dot", {"border-color": c["text"]}),
        (".sampler-node.focused .sampler-node-dot, .sampler-node.dragged .sampler-node-dot",
         {"background-color": c["text"]}),
        # and the rectangle that a drag on the curve selects with
        (".sampler-node-rect", {"background-color": c["text"] + "33", "border-width": f"{widths['hairline']}px",
                                "border-color": c["text"]}),
        (".sampler-bar:hover, .sampler-bar.dragged", {"background-color": c["accent"] + "80"}),
        (".sampler-bar.loop:hover, .sampler-bar.loop.dragged", {"background-color": c["accent2"] + "80"}),
        (".sampler-section-title, .sampler-label", {"color": c["textMuted"], "font-size": f"{sizes['small']}dp"}),
        (".sampler-key", {"background-color": c["text"], "border-right-width": f"{widths['hairline']}px",
                          "border-right-color": c["border"]}),
        (".sampler-key.black", {"background-color": c["background"]}),
        (".sampler-key.outside", {"background-color": c["textMuted"]}),
        (".sampler-key.black.outside", {"background-color": mix(c["background"], c["textMuted"], .4)}),
        (".sampler-key.root", {"background-color": c["accent"]}),
        # Its keyboard's handles: the root key's in the accent, the key range's muted, the one dragged lit; and the
        # toolbar's message, why a load or Normalize Sample failed, standing out
        (".sampler-handle", {"background-color": c["textMuted"]}),
        (".sampler-handle.root", {"background-color": c["accent"]}),
        (".sampler-handle.dragged", {"background-color": c["text"]}),
        (".sampler-message.error", {"color": c["danger"]}),
        # The event received indicator of the sampler and the instruments' rack slots and panels, lit in the accent
        # at incoming notes and controllers
        (".event-indicator", {"background-color": c["textMuted"],
                              "border-radius": f"{theme['radii']['round']}dp"}),
        (".event-indicator.lit", {"background-color": c["accent"]}),
        # The drum machine panel (docs/features/drum-track.md): pads raised when they play something, the selected
        # one framed, muted and soloed-out ones dimmed, soloed ones in the second accent; the selected group and page
        # in the accent, and the toolbar's message standing out
        (".drum-pad", {"color": c["textMuted"], "background-color": c["surface"],
                       "border-color": c["border"], "border-radius": f"{theme['radii']['small']}dp"}),
        (".drum-pad.assigned", {"color": c["text"], "background-color": c["surfaceRaised"]}),
        (".drum-pad.selected", {"border-color": c["accent"]}),
        (".drum-pad.muted, .drum-pad.soloed-out", {"color": c["textMuted"], "background-color": c["background"]}),
        (".drum-pad.soloed", {"border-color": c["accent2"]}),
        (".drum-pad-note, .drum-label", {"color": c["textMuted"], "font-size": f"{sizes['small']}dp"}),
        (".drum-group.selected, .drum-page-tab.selected", {"color": c["accent"]}),
        (".drum-message.error", {"color": c["danger"]}),
        (".modulators-message.error", {"color": c["danger"]}),
        # The Control Room panel (docs/features/control-room.md): the speakers of the main mix it displays as
        # chips and its message line
        (".room-panel-speaker", {"color": c["textMuted"], "background-color": c["surface"],
                                 "font-size": f"{sizes['small']}dp"}),
        (".room-panel-message.error", {"color": c["danger"]}),
        # The MIDI Remote tab (docs/features/controller-surfaces.md): the info line, the controls of the surface with
        # the touched one in the accent and the hovered one in the second accent, the element places shown while
        # developing a script, and the controllers overview with the connected ones lit
        (".midi-remote-info-line", {"background-color": c["surface"], "border-color": c["border"]}),
        (".midi-controller-name, .midi-field-description, .midi-field-value", {"color": c["text"]}),
        (".midi-field-label, .midi-overview-title, .midi-empty", {"color": c["textMuted"]}),
        (".midi-incoming svg.icon", {"image-color": c["textMuted"]}),
        (".midi-incoming.active svg.icon", {"image-color": c["accent"]}),
        (".midi-surface-canvas", {"background-color": c["background"]}),
        (".midi-control", {"color": c["textMuted"], "background-color": c["surface"],
                           "border-color": c["border"], "border-radius": f"{theme['radii']['small']}dp"}),
        (".midi-control.mapped", {"color": c["text"], "background-color": c["surfaceRaised"]}),
        (".midi-control .midi-control-function", {"color": c["textMuted"]}),
        (".midi-control .midi-control-place", {"color": c["textMuted"]}),
        (".midi-remote-panel.rectangles .midi-control", {"border-color": c["warning"]}),
        (".midi-control.touched", {"border-color": c["accent"]}),
        (".midi-control.hovered", {"border-color": c["accent2"]}),
        (".midi-control.shape-circular", {"border-radius": f"{theme['radii']['round']}dp"}),
        # The surface editor's fixed cell grid (g_gridCell in ui/midiremotepanel.cpp), drawn as repeating lines rather
        # than an element per cell
        (".midi-controller-editor-grid", {
            "background-color": c["background"],
            "decorator": f"repeating-linear-gradient(to right, {c['border']} 0, {c['border']} 1px, transparent 1px, "
                         f"transparent 36dp), repeating-linear-gradient(to bottom, {c['border']} 0, "
                         f"{c['border']} 1px, transparent 1px, transparent 36dp)"}),
        (".midi-overview-item", {"color": c["text"], "background-color": c["surface"],
                                 "border-color": c["border"],
                                 "border-radius": f"{theme['radii']['small']}dp"}),
        (".midi-overview-item.selected", {"background-color": c["surfaceRaised"],
                                          "border-color": c["accent"]}),
        (".midi-overview-status", {"color": c["textMuted"]}),
        (".midi-overview-status.connected", {"color": c["success"]}),
        # The audio functions (docs/features/audio-functions.md): Detect Silence's sections along the event, the
        # Spectrum Analyzer's bars with the one D is measured from in the second accent, the Statistics' headings
        (".ds-display, .sa-graph", {"background-color": c["surface"]}),
        (".ds-section", {"background-color": mix(c["surfaceRaised"], c["accent"], .6)}),
        (".ds-peak", {"background-color": c["text"]}),
        (".ds-handle", {"background-color": c["accent2"]}),
        # Tempo Detection's beats (docs/features/tempo-detection.md), those kept by a correction in the second accent
        (".td-beat-line", {"background-color": c["accent"]}),
        (".td-beat:hover .td-beat-line, .td-beat.kept .td-beat-line", {"background-color": c["accent2"]}),
        (".sa-bar", {"background-color": c["accent"]}),
        *[(f".sa-graph.all .sa-bar.channel-{i + 1}", {"background-color": color})
          for i, color in enumerate(c["trackPalette"])],
        (".sa-bar.reference", {"background-color": c["accent2"]}),
        (".sa-graph.all .sa-bar.reference", {"background-color": c["text"]}),
        (".st-header, .st-name", {"color": c["textMuted"]}),
        # The pattern editor (docs/features/pattern-editor.md): empty steps darker every beat, steps lit where they
        # start and dimmer where ties cover them, the selected ones in the second accent, the selected lane's name lit
        (".pattern-editor-body, .pattern-bars", {"background-color": c["surface"]}),
        (".pattern-step", {"background-color": mix(c["surface"], c["border"], .5)}),
        (".pattern-step.beat", {"background-color": c["border"]}),
        (".pattern-step.on", {"background-color": c["accent"]}),
        (".pattern-step.tied", {"background-color": mix(c["surface"], c["accent"], .55)}),
        (".pattern-step.selected", {"background-color": c["accent2"]}),
        (".pattern-lane.selected .pattern-lane-name", {"color": c["accent"]}),
        (".pattern-bar", {"background-color": c["accent"]}),
        # The list editor (docs/features/list-editor.md): lines between the rows, the selected rows lit, those
        # outside the part editing mode dimmed, the events in the event display (muted ones dimmed, p. 1255) and the
        # bars of the value display
        (".list-editor-header", {"color": c["textMuted"], "border-bottom-width": f"{widths['hairline']}px",
                                 "border-bottom-color": c["border"]}),
        (".list-editor-rows .list-row", {"border-bottom-width": f"{widths['hairline']}px",
                                         "border-bottom-color": mix(c["surface"], c["border"], .5)}),
        (".list-editor-body", {"background-color": c["surface"]}),
        # The independent track loop in an editor's ruler (reference manual p. 1142), in the second accent, apart from
        # the project's cycle
        (".ruler-track-loop", {"background-color": c["accent2"] + "80"}),
        (".list-row.selected", {"background-color": mix(c["surface"], c["accent"], .25)}),
        (".list-row.inactive", {"color": c["textMuted"]}),
        (".list-event", {"background-color": mix(c["surfaceRaised"], c["accent"], .6),
                         "border-width": f"{widths['hairline']}px", "border-color": c["accent"]}),
        (".list-row.selected .list-event", {"background-color": c["accent2"], "border-color": c["text"]}),
        (".list-row.muted .list-event", {"background-color": mix(c["surfaceRaised"], c["textMuted"], .55),
                                         "border-color": c["textMuted"]}),
        (".list-row.muted.selected .list-event", {"background-color": mix(c["accent2"], c["textMuted"], .65)}),
        (".list-value", {"background-color": c["accent"]}),
        (".list-row.selected .list-value", {"background-color": c["accent2"]}),
        # Docking windows (docs/features/docking.md): zones, the frame of the zone with the keyboard focus, and strips
        (".docking [zone]", {"background-color": mix(c["background"], c["surface"], .5)}),
        (".docking .zone-frame", {"border-width": f"{widths['focus']}dp", "border-color": c["accent"]}),
        (".docking .strip", {"background-color": c["surface"]}),
        # The line between a strip and the zones
        (".docking .strip, .docking .toolbar", {"border-color": mix(c["border"], c["textMuted"], .35)}),
        # A movable strip's grip, and the drop indicator where a dragged strip goes
        (".docking .strip-grip", {"background-color": c["border"]}),
        (".docking .strip-grip:hover", {"background-color": c["textMuted"]}),
        (".docking .strip-drop", {"background-color": c["accent"]}),
        # The status line (docs/features/status-line.md): a sample rate mismatch, a silent and a lost audio device stand
        # out
        (".status-line .status-field", {"color": c["textMuted"], "font-size": f"{sizes['small']}dp"}),
        (".status-line .mismatch, #silent-device, #missing-input", {"color": c["warning"]}),
        ("#lost-device", {"color": c["danger"]}),
        (".meter-display .meter-values span.over", {"color": c["danger"]}),
        # A meter scale's headroom (reference manual p. 534): a red line
        (".meter-headroom", {"background-color": c["danger"]}),
        # The info line and the inspector (docs/features/inspector.md): the info line's values in another color with
        # several events selected, bypassed and deactivated inserts dimmed
        (".info-line.multiple .info-field", {"color": c["accent"]}),
        (".info-line .info-label, .inspector-label", {"color": c["textMuted"]}),
        (".insert.bypassed, .insert.inactive", {"color": c["textMuted"]}),
        (".insert.empty .insert-name", {"color": c["textMuted"]}),
        # Slots after the pre-/post-fader divider (#113, docs/features/plugin-slots.md): the divider's line and the
        # post-fader slots, which differ in color from the pre-fader ones
        (".insert.post-fader", {"color": c["textMuted"]}),
        # A plugin that couldn't be loaded (#2933), in a slot and as an instrument
        (".insert.not-loaded .insert-name, .instrument-entry.not-loaded .instrument-type", {"color": c["warning"]}),
        (".insert-divider.at .insert-divider-line", {"background-color": c["accent"]}),
        # Where a dragged insert effect lands, as the mixer's drop line
        (".insert-divider.drop .insert-divider-line", {"background-color": c["success"]}),
        # The insert slots' effect selector (#113): a favorite's star in the accent color, the others' dimmed
        ("menuitem svg.effect-favorite", {"color": c["textMuted"]}),
        ("menuitem.favorite svg.effect-favorite", {"color": c["accent"]}),
        # The MIDI effect slots: switched-off ones dimmed, those above the divider, which are recorded, marked at their
        # side, and the divider where it is
        (".inspector .midi-effect-slot.off select", {"color": c["textMuted"]}),
        (".inspector .midi-effect-slot.recorded", {"border-left-color": c["accent"]}),
        (".inspector .midi-divider.at .midi-divider-line", {"background-color": c["accent"]}),
        # The pool's message line (docs/features/pool.md): why a pool command failed stands out
        (".pool-message.error", {"color": c["danger"]}),
        # The audio performance monitor (docs/features/performance.md): the graph's lines with their numbers in the same
        # color, its dropouts, and the indicators that something dropped out
        (".performance-graph", {"background-color": c["background"],
                                "border": f"{widths['hairline']}dp {c['border']}"}),
        (".performance-graph curve.load", {"stroke-color": c["accent2"], "stroke-width": f"{widths['focus']}dp"}),
        (".performance-graph curve.peak", {"stroke-color": c["accent"], "stroke-width": f"{widths['hairline']}dp"}),
        (".performance-graph event-lanes.dropouts", {"color": c["danger"], "stroke-color": "transparent"}),
        (".performance-number.load", {"color": c["accent2"]}),
        (".performance-number.peak", {"color": c["accent"]}),
        (".performance-label, .performance-plugin .track, .performance-scale", {"color": c["textMuted"]}),
        (".performance-monitor button.overload", {"color": c["danger"], "border-color": c["danger"]}),
        # The media rack (docs/features/media-rack.md): lengths, tempos, vendors and column values dimmed, the columns'
        # titles with them, folders that the library scans in the accent color, and errors
        (".media-list span.detail, .media-list span.col, .media-columns", {"color": c["textMuted"]}),
        (".media-list listitem.folder.scanned span.name", {"color": c["accent"]}),
        (".media-message.error", {"color": c["danger"]}),
        # The previewer's selection range over the waveform (reference manual p. 785), like the tools' one
        (".media-rack .media-selection", {"border-width": f"{widths['hairline']}dp", "border-color": c["text"],
                                          "background-color": c["text"] + "33"}),
        # The edit history (docs/features/edit-history.md): undone steps dimmed, and the separator after the done ones
        (".history tr.undone, .history tr.undone input.text", {"color": c["textMuted"]}),
        (".history .history-separator", {"background-color": c["accent"]}),
        # The mixer's History tab (docs/features/mixer-window.md): the line between the done and the undone changes
        (".mixer-history-line", {"background-color": c["accent"]}),
        # The transport bar's Left and Right Divider (docs/features/transport-bar.md)
        (".transport-divider", {"background-color": c["border"]}),
        # The quantize panel's grid display (docs/features/quantize.md): the grid positions and the catch range around
        # them
        (".quantize-display", {"background-color": c["surface"]}),
        (".quantize-line", {"background-color": c["accent"]}),
        (".quantize-catch", {"background-color": c["accent"] + "33"}),
        # The on-screen keyboard (docs/features/onscreen-keyboard.md): white and black keys, lit while they sound
        (".onscreen-keyboard .white-key", {"background-color": c["text"], "color": c["background"],
                                           "border-color": c["border"]}),
        (".onscreen-keyboard .black-key", {"background-color": c["background"], "color": c["textMuted"],
                                           "border-color": c["border"]}),
        (".onscreen-keyboard .white-key.pressed, .onscreen-keyboard .black-key.pressed",
         {"background-color": c["accent"]}),
        # Its pitch bend and modulation indicators: a dark track and the value in the accent color (#691)
        (".onscreen-keyboard .keyboard-wheel", {"background-color": c["background"], "border-color": c["border"],
                                                "border-width": f"{widths['hairline']}dp"}),
        (".onscreen-keyboard .keyboard-wheel-value", {"background-color": c["accent"]}),
        # Menu bars (docs/features/main-menu.md): flat menu titles, lit under the mouse, the items' keys, and the arrows
        # of items with a submenu
        ("menubar", {"background-color": c["surface"]}),
        ("menubar button", {"decorator": "none", "color": c["text"]}),
        ("menubar button:hover", {"decorator": skin("menu-item-hover")}),
        # The transport's locators, punch points and amounts smaller than its positions, so that all sections fit 1280 dp
        # and so are the ruler tracks' offsets, to fit the track list's default controls area, and the list
        # editor's positions, to leave its value display room in the editor window's default size
        (".transport textdisplay[time]:not([time=position]), .track-list .track-controls textdisplay.time-offset, "
         ".list-row .list-cell[field=start], .list-row .list-cell[field=end], .list-row .list-cell[field=length]",
         {"font-size": f"{sizes['small']}dp"}),
        ("menuitem .menu-keys", {"color": c["textMuted"]}),
        (".name-tag", {"color": c["textMuted"], "border-color": c["border"], "font-size": f"{sizes['extraSmall']}dp"}),
        ("menuitem > .menu-arrow", {"decorator": skin("dropdown-arrow")}),
    ]
    # The time display window's digits at each of its sizes (docs/features/transport-bar.md), a line twice as high.
    rules.extend((f".time-display.size-{i}", {"font-size": f"{size}dp", "line-height": f"{2 * size}dp"})
                 for i, size in enumerate(theme["timeDisplaySizes"]))

    # The flat widgets' rules come with their own focus twins, the same in every theme
    rules = with_focus_rings(rules, skin("focus-ring")) + flat_rules(theme, skin, on_accent)
    lines = ["/* SPDX-License-Identifier: GPL-3.0-or-later */",
             f"/* The {name} theme: colors, fonts and skins of GNUbase's widgets (docs/features/themes.md). Generated by",
             "   tools/skin/generate.py: change the generator and run it again rather than editing this file. */",
             f"@media (theme: {name})", "{"]
    for selector, declarations in rules:
        lines.append(f"	{selector}")
        lines.append("	{")
        lines.extend(f"		{prop}: {value};" for prop, value in declarations.items())
        lines.append("	}")
    lines.append("}")
    return "\n".join(lines) + "\n"


def focusable(selector: str) -> bool:
    """Whether a selector's last part is a FOCUSABLE widget in a state it can have with the focus: checked, hovered or
    pressed, not disabled or focused.

    The widget may have classes, attributes and an id, and exclude classes with :not(), as the bars' buttons do.
    """
    widget, *states = selector.split(" ")[-1].split(":")
    return (any(widget == f or widget.startswith((f + ".", f + "[", f + "#")) for f in FOCUSABLE)
            and all(s in ("checked", "hover", "active") or s.startswith("not(") for s in states))


def with_focus_rings(rules: list, ring: str) -> list:
    """The rules, then for each that gives a FOCUSABLE widget a skin its :focus-visible twin with the ring.

    The twins come after the rules (flat_rules, which follow them, add their own), so the ring also shows on a hovered
    widget, and in the rules' order, so that a hovered or pressed widget with the focus keeps the skin of that state.
    The ring is the first decorator, because RmlUi draws the first one on top.
    """
    twins = []
    for selector, declarations in rules:
        decorator = declarations.get("decorator")
        parts = [part + ":focus-visible" for part in selector.split(", ") if focusable(part)]
        if decorator is not None and parts:
            twins.append((", ".join(parts), {"decorator": ring if decorator == "none" else f"{ring}, {decorator}"}))
    return rules + twins


def write_theme(root: Path, name: str, theme: dict) -> dict:
    dest = root / name
    if dest.exists(): shutil.rmtree(dest)
    dest.mkdir(parents=True)
    assets = {}
    for asset in NINE_NAMES:
        w, h, data, slices = nine_svg(asset, theme)
        filename = asset + ".svg"
        (dest / filename).write_text(data, encoding="utf-8", newline="\n")
        assets[asset] = {"file": filename, "width": w, "height": h, "slice": slices}
        if asset in FLAT_ONLY and not theme["flat"]:
            assets[asset]["unused"] = True
    for asset in FIXED_NAMES:
        w, h, data = fixed_svg(asset, theme)
        filename = asset + ".svg"
        (dest / filename).write_text(data, encoding="utf-8", newline="\n")
        assets[asset] = {"file": filename, "width": w, "height": h}
    manifest = {"theme": name, "displayName": theme["displayName"], "units": "dp", "assets": assets}
    (dest / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8", newline="\n")
    (dest / "tokens.json").write_text(json.dumps(tokens_for(theme), indent=2) + "\n", encoding="utf-8", newline="\n")
    (dest / "theme.rcss").write_text(theme_rcss(name, theme, manifest), encoding="utf-8", newline="\n")
    return manifest


def asset_gallery(theme_name: str, manifest: dict) -> str:
    cards = []
    for name, item in manifest["assets"].items():
        src = f"{theme_name}/{item['file']}"
        one_w, one_h = item["width"], item["height"]
        stretch = ""
        if "slice" in item:
            s = item["slice"]
            slice_values = f"{s['top']} {s['right']} {s['bottom']} {s['left']}"
            examples = []
            for width, height in ((52, 28), (96, 40), (142, 58)):
                examples.append(f'<span class="slice" style="width:{width}px;height:{height}px;border-width:{s["top"]}px {s["right"]}px {s["bottom"]}px {s["left"]}px;border-image-source:url(\'{src}\');border-image-slice:{slice_values} fill"></span>')
            stretch = '<div class="stretches">' + "".join(examples) + "</div>"
        cards.append(f'<article class="asset"><code>{html.escape(name)}</code><div class="native"><img src="{src}" width="{one_w}" height="{one_h}" alt=""><img src="{src}" width="{one_w*2}" height="{one_h*2}" alt=""></div>{stretch}</article>')
    return "".join(cards)


def scene(theme_name: str, theme: dict) -> str:
    c = theme["colors"]
    vars_ = ";".join(f"--{k}:{v}" for k, v in c.items() if isinstance(v, str))
    return f'''<section class="scene" style="{vars_}">
      <div class="scene-dialog"><div class="scene-title">Channel Settings <span>×</span></div>
        <div class="scene-tabs"><b>General</b><span>Routing</span><span>Inserts</span></div>
        <div class="scene-body"><div class="form"><label>Track name</label><div class="input focus">Lead Synth</div>
          <label>Output</label><div class="input">Stereo Out <i>⌄</i></div>
          <div class="buttons"><button>Cancel</button><button class="primary">Apply</button><button disabled>Disabled</button></div>
          <div class="list"><div>Analog Synth</div><div class="selected">Lead Synth</div><div>Warm Pad</div></div></div>
          <div class="channel"><strong>Lead Synth</strong><div class="knob"><img src="{theme_name}/knob-base.svg"><img src="{theme_name}/knob-pointer.svg"></div>
            <div class="mixbody"><div class="fader"><div></div></div><div class="meter"><img src="{theme_name}/meter-fill.svg"></div></div>
            <div class="toggles"><span>M</span><span>S</span><span class="rec">R</span></div><em>5 &nbsp; Lead Synth</em></div>
        </div></div></section>'''


def write_preview(root: Path, manifests: dict) -> None:
    theme_sections = []
    for name, theme in THEMES.items():
        theme_sections.append(f'<section class="theme"><h2>{name}</h2>{scene(name, theme)}<details><summary>All {len(manifests[name]["assets"])} assets — 1×, 2×, and 9-slice stretch tests</summary><div class="gallery">{asset_gallery(name, manifests[name])}</div></details></section>')
    page = '''<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!doctype html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>GNUbase widget skin preview</title><style>
*{box-sizing:border-box}body{margin:0;background:#25282e;color:#f4f5f7;font:13px/1.4 system-ui,-apple-system,"Segoe UI",sans-serif}header{padding:20px 24px;background:#17191d;border-bottom:1px solid #444}h1{margin:0 0 4px;font-size:22px}header p{margin:0;color:#bfc4cc}.themes{display:grid;grid-template-columns:repeat(3,minmax(350px,1fr));gap:16px;padding:16px}.theme{min-width:0}.theme>h2{margin:0;padding:10px 14px;background:#181a1e;border:1px solid #444;border-radius:7px 7px 0 0;text-transform:capitalize}.scene{background:var(--background);color:var(--text);padding:16px;height:460px;border:1px solid #444}.scene-dialog{height:100%;background:var(--surface);border:1px solid var(--border);border-radius:7px;overflow:hidden;box-shadow:0 10px 22px #0005}.scene-title{height:40px;padding:10px 14px;font-weight:650;background:var(--surfaceRaised);border-bottom:1px solid var(--border)}.scene-title span{float:right;color:var(--textMuted)}.scene-tabs{height:38px;display:flex;gap:4px;padding:5px 9px 0;background:var(--surface);border-bottom:1px solid var(--border)}.scene-tabs>*{padding:7px 12px;color:var(--textMuted)}.scene-tabs b{color:var(--text);border-bottom:2px solid var(--accent)}.scene-body{display:grid;grid-template-columns:1fr 120px;gap:14px;padding:14px}.form label{display:block;color:var(--textMuted);font-size:11px;margin:5px 0}.input{height:31px;padding:6px 9px;background:var(--background);border:1px solid var(--border);border-radius:5px}.input.focus{border-color:var(--accent)}.input i{float:right;color:var(--textMuted)}.buttons{display:flex;gap:6px;margin:13px 0}.buttons button{padding:6px 10px;color:var(--text);background:var(--surfaceRaised);border:1px solid var(--border);border-radius:5px}.buttons .primary{color:#fff;background:var(--accent);border-color:var(--accent)}.buttons button:disabled{opacity:.45}.list{border:1px solid var(--border);border-radius:5px;overflow:hidden}.list div{padding:7px 9px;border-bottom:1px solid var(--border)}.list div:last-child{border:0}.list .selected{background:color-mix(in srgb,var(--accent) 25%,var(--surfaceRaised));border-left:2px solid var(--accent)}.channel{position:relative;padding:9px 9px 34px;text-align:center;background:var(--surfaceRaised);border:1px solid var(--border);border-radius:5px}.channel strong{display:block;color:var(--accent2);font-size:11px;white-space:nowrap;overflow:hidden}.knob{position:relative;width:40px;height:40px;margin:10px auto}.knob img{position:absolute;inset:0}.mixbody{height:165px;display:flex;justify-content:center;gap:13px}.fader{position:relative;width:12px;height:145px;margin-top:8px;background:var(--background);border:1px solid var(--border);border-radius:5px}.fader div{position:absolute;left:-5px;top:55px;width:20px;height:11px;background:var(--surfaceRaised);border:1px solid var(--accent);border-radius:3px}.meter{position:relative;width:12px;height:145px;overflow:hidden;background:var(--background);border:1px solid var(--border);border-radius:3px}.meter img{position:absolute;bottom:0;left:-1px;width:12px;height:96px}.toggles{display:flex;justify-content:center;gap:4px}.toggles span{padding:3px 6px;background:var(--surface);border:1px solid var(--border);border-radius:3px}.toggles .rec{color:#fff;background:var(--danger);border-color:var(--danger)}.channel em{position:absolute;bottom:0;left:0;right:0;padding:5px 2px;color:#fff;background:var(--accent2);font-style:normal;font-size:10px}details{background:#181a1e;border:1px solid #444;border-top:0}summary{cursor:pointer;padding:10px 13px;color:#cbd0d8}.gallery{padding:8px;display:grid;grid-template-columns:1fr;gap:7px}.asset{padding:7px;background:#21242a;border:1px solid #3c414a;border-radius:5px;overflow:hidden}.asset code{display:block;color:#d9deea;font-size:11px;overflow-wrap:anywhere}.native{min-height:48px;display:flex;align-items:center;gap:12px;padding:6px;background:repeating-conic-gradient(#30343b 0 25%,#272a30 0 50%) 0/12px 12px}.native img{object-fit:contain;image-rendering:auto}.stretches{display:flex;flex-wrap:wrap;gap:6px;align-items:center;padding-top:6px}.slice{display:inline-block;border-style:solid;border-image-repeat:stretch}@media(max-width:1150px){.themes{grid-template-columns:1fr}.gallery{grid-template-columns:repeat(2,1fr)}}@media(max-width:650px){.themes{padding:8px}.gallery{grid-template-columns:1fr}.scene-body{grid-template-columns:1fr 110px}}
</style></head><body><header><h1>GNUbase widget skins</h1><p>Offline comparison: composed controls first, then every source asset at 1× and 2× with three stretch tests for each 9-slice.</p></header><main class="themes">''' + "".join(theme_sections) + "</main></body></html>\n"
    (root / "preview.html").write_text(page, encoding="utf-8", newline="\n")


def write_readme(root: Path, count: int) -> None:
    nine = ", ".join(f"`{n}`" for n in NINE_NAMES)
    text = f'''# GNUbase widget skins

Generated by `python tools/skin/generate.py resources/themes`. The generator is the source of truth; edit its theme tokens and regenerate rather than hand-editing SVG output. CI's format job runs the generator into a temporary folder and fails when its output differs from this folder, naming the files that differ; check it yourself in place with `python tools/skin/generate.py resources/themes`, after which `git status --short resources/themes` lists the files the run changed. That works on every checkout; `diff -rq` against a temporary folder, as CI does, also lists every file of a Windows checkout made before the themes had LF line endings, which keeps them with CRLF until they are checked out again. `tests/theme_tests.cpp` checks every theme against the rules below.

## Layout and naming

Each theme (`gnubase`, `dark`, `light`, `high-contrast`) contains {count} SVG assets, `manifest.json`, `tokens.json`, and `theme.rcss`. Stateful assets use `<component>-<state>.svg`. Manifest dimensions and slice insets are dp at 1×. Fixed assets omit `slice`.

A few skins belong to the flat look alone ({", ".join(f"`{n}`" for n in sorted(FLAT_ONLY))}): every theme has them, and the other themes' manifests mark them `"unused": true`, since their style sheets don't use them.

The manifest's `theme` is the theme's id, the folder's name, which the user setting `ui.theme` stores; its `displayName` is what the UI shows for the theme, through `gnubase.ui.themes()`, so no document names a theme.

`theme.rcss` is the theme's style sheet: the colors, fonts, and skins of every widget state, all inside `@media (theme: <name>)`. GNUbase gives every document the shared style sheets in `resources/styles` and every theme's style sheet, and activates the theme the user chose; see `docs/features/themes.md`.

## 9-slice assets

{nine}.

Use the manifest's `left`, `top`, `right`, and `bottom` inset values. Corners are wholly inside those insets; only edges and centers should stretch. In RCSS they are drawn with `decorator: svg-ninepatch(<file>, <top> <right> <bottom> <left>)`, which rasterizes each skin once per UI scale. The offline `preview.html` renders every 9-slice at three sizes using CSS `border-image`.

## Rendering rules

- SVG user units are dp and match each file's `viewBox`, `width`, and `height`.
- Artwork uses the LunaSVG-safe subset: basic shapes and paths, groups, definitions, gradients, clipping/masking, opacity, and transforms. It contains no text, CSS, filters, scripts, raster images, or external references.
- Hairlines are aligned to half pixels where practical. Rounded controls use tokenized 3–6 dp radii.
- Soft default-theme glows are made from stacked translucent vector strokes; there are no blur filters. Dark is restrained, and light and high contrast have no glow.
- UI labels belong in RmlUi, not in the skin SVGs. Fixed layers such as `knob-pointer.svg` are intended to be transformed by application code around their center.
- `meter-fill.svg` is a full-height bottom-to-top gradient. Clip or crop it from the top to show the current level; overlay `meter-peak.svg` at the held peak.
- Colors, radii, border widths, and font sizes are in `tokens.json`. Track palette order is magenta, cyan, purple, teal, amber, coral, violet, blue.
- All generated source and output is GPL-3.0-or-later and carries an SPDX identifier.
'''
    (root / "README.md").write_text(text, encoding="utf-8", newline="\n")


def main() -> int:
    if len(sys.argv) != 2:
        print("Usage: python tools/skin/generate.py resources/themes", file=sys.stderr)
        return 2
    root = Path(sys.argv[1])
    root.mkdir(parents=True, exist_ok=True)
    manifests = {name: write_theme(root, name, theme) for name, theme in THEMES.items()}
    write_preview(root, manifests)
    write_readme(root, len(NINE_NAMES) + len(FIXED_NAMES))
    print(f"Wrote {len(manifests)} themes x {len(NINE_NAMES) + len(FIXED_NAMES)} SVG assets to {root}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
