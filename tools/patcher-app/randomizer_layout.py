"""Place native settings controls and draw ticks aligned with the Tk scale thumb."""
import tkinter as tk
from tkinter import font, ttk

from menu_style import PALETTE


def slider_ticks(parent, slider, control):
    face = font.nametofont("TkSmallCaptionFont")
    marks = tk.Canvas(parent, width=1, height=face.metrics("linespace") + 8, borderwidth=0, highlightthickness=0,
                      background=PALETTE["fill"], takefocus=False)
    marks.pack(fill="x")
    low, high, step = int(control.minimum), int(control.maximum), int(control.step)
    major = int(control.tick_interval) or max(step, (high - low) // 4)
    minor = max(step, major // 10)
    def draw(_event):
        marks.delete("all")
        left = slider.coords(low)[0]
        right = slider.coords(high)[0]
        if right <= left or high <= low:
            return
        def x(value):
            return left + (value - low) * (right - left) / (high - low)
        for value in range(low, high + 1, minor):
            marks.create_line(x(value), 0, x(value), 3, fill=PALETTE["dim"])
        last_end = 0
        for value in [*range(low, high, major), high]:
            center = x(value)
            marks.create_line(center, 0, center, 6, fill=PALETTE["border"])
            half = face.measure(str(value)) / 2
            if value in (low, high) or (center - half > last_end + 3 and center + half < right - face.measure(str(high)) / 2 - 3):
                marks.create_text(center, 6, text=str(value), anchor="n", font=face, fill=PALETTE["text"])
                last_end = center + half
    marks.bind("<Configure>", draw)
    return marks


def wild_layout(form, controls):
    """Return each control's parent and grid cell, retaining the game's visible FVX options."""
    header = ttk.Frame(form)
    header.grid(row=0, column=0, columnspan=2, sticky="ew")
    left, right = ttk.Frame(form), ttk.Frame(form)
    def reflow(width):
        wide = width >= left.winfo_reqwidth() + right.winfo_reqwidth() + 32
        left.grid(row=1, column=0, sticky="new", padx=(0, 4))
        right.grid(row=1 if wide else 2, column=1 if wide else 0, sticky="new", padx=(4 if wide else 0, 0))
        form.columnconfigure(0, weight=1)
        form.columnconfigure(1, weight=1 if wide else 0)
    groups = {}
    def section(column, name):
        box = ttk.LabelFrame(column, text=name, padding=(8, 5))
        box.pack(fill="x", pady=(0, 6))
        box.columnconfigure(0, weight=1)
        groups[name] = box
    for name in ("Replacements Per Species", "Type Restrictions", "Evolution Restrictions"):
        section(left, name)
    section(right, "Encounter Options")
    section(right, "Catch Rate and Levels")
    rows = {}
    positions = {}
    # Keep the enabling checkbox immediately above each slider.
    rates = ("wpSetMinimumCatchRateCheckBox", "wpSetMinimumCatchRateSlider",
             "wpPercentageLevelModifierCheckBox", "wpPercentageLevelModifierSpinSlider")
    def order(c):
        if c.key in rates:
            return (1, rates.index(c.key), 0)
        row, col, *_ = map(int, c.path.rsplit("/", 1)[-1].split(","))
        return (0, row, col)
    for c in sorted(controls, key=order):
        if c.key == "wpRandomizeWildPokemonCheckBox":
            parent = header
        elif c.section in groups:
            parent = groups[c.section]
        else:
            parent = groups["Catch Rate and Levels" if c.key in rates else "Encounter Options"]
        row = rows.get(parent, 0)
        positions[c.key] = (parent, f"/{row},0,1,1")
        rows[parent] = row + 1
    return positions, reflow
