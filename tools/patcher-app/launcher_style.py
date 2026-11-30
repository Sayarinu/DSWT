"""Tk surfaces shared by the patcher and randomizer tabs."""
import tkinter as tk
from tkinter import font, ttk

from menu_style import PALETTE as P, measure, text_runs


def configure(root):
    for name in ("TkDefaultFont", "TkTextFont", "TkMenuFont", "TkHeadingFont"):
        face = font.nametofont(name)
        face.configure(size=max(10, face.cget("size")), weight="bold" if name == "TkHeadingFont" else "normal")
    style = ttk.Style(root)
    style.theme_use("clam")
    style.configure(".", background=P["fill"], foreground=P["text"], bordercolor=P["border"],
                    lightcolor=P["inner"], darkcolor=P["border"], focuscolor=P["label"])
    style.configure("TNotebook", background=P["stripe_a"], tabmargins=(6, 4, 0, 0), borderwidth=0)
    style.configure("TNotebook.Tab", padding=(16, 5), font="TkHeadingFont")
    style.map("TNotebook.Tab", background=[("selected", P["title"]), ("!selected", P["inner"])],
              foreground=[("selected", P["title_text"]), ("disabled", P["text"])])
    style.configure("Sections.TNotebook", tabposition="wn", tabmargins=(0, 0, 6, 0))
    style.configure("Sections.TNotebook.Tab", padding=(10, 5), anchor="w", font="TkDefaultFont")
    style.map("Sections.TNotebook.Tab", background=[("selected", P["label"]), ("!selected", P["fill"])],
              foreground=[("selected", "white")])
    style.configure("TLabelframe", borderwidth=2, relief="solid")
    style.configure("TLabelframe.Label", foreground=P["label"], font="TkHeadingFont")
    style.configure("TButton", background=P["inner"], padding=(8, 4))
    style.configure("Primary.TButton", background=P["label"], foreground="white", font="TkHeadingFont")
    style.map("Primary.TButton", background=[("active", P["title"]), ("disabled", P["border"])])
    for kind in ("TCheckbutton", "TRadiobutton"):
        style.configure(kind, indicatorsize=14)
        style.map(kind, background=[("active", P["inner"])], indicatorbackground=[("selected", P["label"])])


def pixel_title(parent, text):
    scale = 2
    canvas = tk.Canvas(parent, width=measure(text)*scale + 3, height=18, bg=P["title"],
                       highlightthickness=0, borderwidth=0)
    for offset, ink in ((1, P["title_shadow"]), (0, P["title_text"])):
        for x, y, length in text_runs(text, offset, offset):
            canvas.create_rectangle(x*scale, y*scale, (x+length)*scale, (y+1)*scale, fill=ink, width=0)
    return canvas


def stripes(canvas, event):
    canvas.delete("stripe")
    for x in range(-event.height, event.width, 24):
        canvas.create_line(x, event.height, x+event.height, 0, width=10, fill=P["stripe_b"], tags="stripe")
    canvas.tag_lower("stripe")
