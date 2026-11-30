"""Tk surfaces shared by the patcher and randomizer tabs."""
import tkinter as tk
from tkinter import font, ttk

from menu_style import PALETTE as P, frame, measure, text_runs


def configure(root):
    for name in ("TkDefaultFont", "TkTextFont", "TkMenuFont", "TkHeadingFont"):
        face = font.nametofont(name)
        face.configure(size=max(10, face.cget("size")), weight="bold" if name == "TkHeadingFont" else "normal")
    style = ttk.Style(root)
    style.theme_use("clam")
    style.configure(".", background=P["fill"], foreground=P["text"], bordercolor=P["border"],
                    lightcolor=P["inner"], darkcolor=P["border"], focuscolor=P["label"])
    # Nine-slice the patcher's own pixel frame so wider controls keep the same corners.
    root.panel_images = []
    for fill, border in (("fill", "border"), ("title", "label"), ("inner", "message_border")):
        image = tk.PhotoImage(master=root, width=16, height=16)
        for x, y, w, h, ink in frame(0, 0, 16, 16, border):
            image.put(P[fill if ink == "fill" else ink], to=(x, y, x+w, y+h))
        root.panel_images.append(image)
    normal, selected, active = root.panel_images
    style.element_create("dswt.panel", "image", normal, ("selected", selected), ("pressed", selected),
                         ("active", active), border=5, sticky="nsew")
    style.layout("TButton", [("dswt.panel", {"sticky": "nsew", "children": [
        ("Button.padding", {"sticky": "nsew", "children": [("Button.focus", {"sticky": "nsew", "children": [
            ("Button.label", {"sticky": "nsew"})]})]})]})])
    style.layout("Page.Toolbutton", style.layout("TButton"))
    style.configure("Page.Toolbutton", anchor="center", padding=(2, 1))
    style.map("Page.Toolbutton", foreground=[("selected", P["title_text"]), ("disabled", P["dim"])])
    style.layout("Launcher.Toolbutton", style.layout("Page.Toolbutton"))
    style.configure("Launcher.Toolbutton", anchor="center", padding=(4, 3), font="TkHeadingFont")
    style.map("Launcher.Toolbutton", foreground=[("disabled", P["dim"]), ("selected", P["title_text"])])
    style.configure("TLabelframe", borderwidth=2, relief="solid")
    style.configure("TLabelframe.Label", foreground=P["label"], font="TkHeadingFont")
    style.configure("TButton", background=P["inner"], padding=(8, 4))
    style.configure("Primary.TButton", foreground=P["label"], font="TkHeadingFont")
    style.map("TButton", foreground=[("disabled", P["dim"]), ("pressed", P["title_text"])])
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
