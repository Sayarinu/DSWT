"""The DSWT settings editor. Every visible control uses the selected cartridge's FVX model."""
import html
from pathlib import Path
import re
import secrets
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

from launcher_style import pixel_title, stripes
from randomizer_layout import slider_ticks, wild_layout

from menu_style import PALETTE

RELATIVES_BIT = 0
TOOLS = ("Presets & Seeds", "Custom Names", "Batch Export")
PAGE_LABELS = {"Pokemon Traits": "Traits", "Starters, Statics & Trades": "Starters & Trades",
               "Moves & Movesets": "Moves", "Foe Pokemon": "Trainers", "Wild Pokemon": "Wild Encounters",
               "TM/HMs & Tutors": "TMs & Tutors", "Misc. Tweaks": "Misc. Tweaks"}
PAGE_COLUMNS = 4
NAME_GROUPS = ("Trainer names", "Trainer classes", "Doubles names", "Doubles classes", "Pokémon nicknames")


def plain(text):
    return html.unescape(re.sub(r"<[^>]*>", "", re.sub(r"<br\s*/?>", " ", text, flags=re.I))).replace("Pokemon", "Pokémon").replace("&&", "&")


def button_label(text):
    # Keep game abbreviations such as TMs, EXP, and ROM exactly as upstream spells them.
    return re.sub(r"(?<![\w’'])[^\W\d_][\w’']*", lambda m: m[0][0].upper() + m[0][1:], plain(text))


class RandomizerTab:
    def __init__(self, patcher, session):
        self.patcher, self.session = patcher, session
        self.top = top = tk.Canvas(patcher.random_tab, highlightthickness=0, background=PALETTE["stripe_a"])
        top.pack(fill="both", expand=True)
        top.bind("<Configure>", lambda event: stripes(top, event))
        self.busy = False
        self.reflow = None
        self.widgets = {}
        self.seed = tk.StringVar()
        self.log = tk.BooleanVar()
        self.status = tk.StringVar()
        self.result = None
        self.batch_count = tk.StringVar(value="10")
        self.batch_start = tk.StringVar(value="1")
        self.name_fields = []
        self.names_dirty = False
        self.top.columnconfigure(1, weight=1)
        self.top.rowconfigure(2, weight=1)

        heading = tk.Frame(top, bg=PALETTE["title"], padx=10, pady=4)
        heading.grid(row=0, column=0, columnspan=2, sticky="ew")
        pixel_title(heading, "RANDOMIZER").pack(side="left")
        tk.Label(heading, text=plain(session.name), fg=PALETTE["title_text"], bg=PALETTE["title"]).pack(side="right")
        self.tabs = list(dict.fromkeys(c.tab for c in session.controls.values())) + list(TOOLS)
        rail = tk.Frame(top, background=PALETTE["stripe_a"])
        rail.grid(row=1, column=0, columnspan=2, sticky="ew", padx=4, pady=(2, 0))
        self.page = tk.IntVar(value=0)
        self.page_buttons = []
        for column in range(PAGE_COLUMNS):
            rail.columnconfigure(column, weight=1, uniform="pages")
        for index, title in enumerate(self.tabs):
            label = PAGE_LABELS.get(title, title)
            button = ttk.Radiobutton(rail, text=plain(label), variable=self.page, value=index,
                                     style="Page.Toolbutton", command=self.show_tab)
            button.grid(row=index // PAGE_COLUMNS, column=index % PAGE_COLUMNS, sticky="ew")
            self.page_buttons.append(button)
        panel = tk.Frame(top, highlightthickness=2, highlightbackground=PALETTE["border"])
        panel.grid(row=2, column=0, columnspan=2, sticky="nsew", padx=5, pady=3)
        self.canvas = tk.Canvas(panel, bg=PALETTE["fill"], highlightthickness=0, borderwidth=0)
        scroll = ttk.Scrollbar(panel, command=self.canvas.yview)
        self.canvas.configure(yscrollcommand=scroll.set)
        horizontal = ttk.Scrollbar(panel, orient="horizontal", command=self.canvas.xview)
        def horizontal_range(first, last):
            horizontal.set(first, last)
            if float(first) <= 0 and float(last) >= 1:
                horizontal.grid_remove()
            else:
                horizontal.grid()
        self.canvas.configure(xscrollcommand=horizontal_range)
        panel.rowconfigure(0, weight=1)
        panel.columnconfigure(0, weight=1)
        scroll.grid(row=0, column=1, sticky="ns")
        horizontal.grid(row=1, column=0, sticky="ew")
        self.canvas.grid(row=0, column=0, sticky="nsew")
        self.form = ttk.Frame(self.canvas, padding=6)
        frame = self.canvas.create_window((0, 0), anchor="nw", window=self.form)
        def fit(_event=None):
            if self.reflow:
                self.reflow(self.canvas.winfo_width())
            self.canvas.itemconfigure(frame, width=max(self.canvas.winfo_width(), self.form.winfo_reqwidth()))
            self.canvas.configure(scrollregion=self.canvas.bbox("all"))
        self.form.bind("<Configure>", fit)
        self.canvas.bind("<Configure>", fit)
        self.wheel_bindings = []
        for sequence, step in (("<MouseWheel>", 0), ("<Button-4>", -1), ("<Button-5>", 1)):
            def wheel(event, step=step):
                if not self.patcher.on_patcher() and str(event.widget).startswith(str(self.form)):
                    self.canvas.yview_scroll(step or (-1 if event.delta > 0 else 1), "units")
            self.wheel_bindings.append((sequence, patcher.root.bind(sequence, wheel, add="+")))
        footer = ttk.Frame(top, padding=(6, 3), borderwidth=2, relief="solid")
        footer.grid(row=3, column=0, columnspan=2, sticky="ew", padx=5, pady=(0, 4))
        footer.columnconfigure(1, weight=1)
        ttk.Label(footer, text="Seed").grid(row=0, column=0, padx=(0, 4))
        ttk.Entry(footer, textvariable=self.seed, width=12).grid(row=0, column=1, sticky="ew")
        self.log_button = ttk.Checkbutton(footer, text="Save Spoiler Log", variable=self.log)
        self.log_button.grid(row=0, column=2, padx=4)
        self.save_button = ttk.Button(footer, text="Save Randomized ROM", style="Primary.TButton", command=lambda: self.run(self.save))
        self.save_button.grid(row=0, column=3)
        status = tk.Label(footer, textvariable=self.status, height=2, anchor="w", justify="left",
                          bg=PALETTE["fill"], fg=PALETTE["text"])
        status.grid(row=1, column=0, columnspan=4, sticky="ew")
        status.bind("<Configure>", lambda e: status.configure(wraplength=max(1, e.width-4)))
        self.show_tab()

    def run(self, action):
        if self.busy:
            return
        try:
            action()
        except (OSError, ValueError) as error:
            messagebox.showerror("DSWT Randomizer", str(error), parent=self.top)

    def close(self):
        if self.busy:
            return
        for sequence, binding in self.wheel_bindings:
            self.patcher.root.unbind(sequence, binding)
        self.session.close()
        self.top.destroy()
        self.patcher.editor = None

    def show_tab(self):
        selection = self.page.get()
        if self.names_dirty:
            self.run(self.save_names)
            if self.names_dirty:
                self.page.set(self.tabs.index("Custom Names"))
                return
        self.reflow = None
        for col in range(self.form.grid_size()[0]):
            self.form.columnconfigure(col, weight=0)
        self.name_fields.clear()
        self.widgets.clear()
        self.captions = {}
        for child in self.form.winfo_children():
            child.destroy()
        tab = self.tabs[selection]
        if tab in TOOLS:
            {"Presets & Seeds": self.presets, "Custom Names": self.custom_names, "Batch Export": self.batch_options}[tab]()
            self.canvas.yview_moveto(0)
            return
        groups = {}
        self.numeric_entries = {}
        controls = [c for c in self.session.controls.values() if c.tab == tab]
        paths = {c.path for c in controls}
        layout = self.session.layout.get(tab, [])
        paths.update(path for kind, path, _ in layout if kind == "caption")
        parents = {"": self.form}
        placements = {}
        if tab == "Wild Pokemon":
            placements, self.reflow = wild_layout(self.form, controls)
            layout = []
        elif layout:
            # Give each top-level section the available width, including paired panels.
            for c in controls:
                cell = c.path.split("/")[1]
                _, column, _, _ = map(int, cell.split(","))
                self.form.columnconfigure(column, weight=1)

        def grid_at(widget, path, sticky):
            cell = path.rsplit("/", 1)[-1]
            row, col, height, width = map(int, cell.split(","))
            widget.grid(row=max(0, row), column=max(0, col), rowspan=max(1, height),
                        columnspan=max(1, width), sticky=sticky, padx=3, pady=2)

        for kind, path, title in layout:
            if not path or not any(p == path or p.startswith(path + "/") for p in paths):
                continue
            parent = parents[path.rpartition("/")[0]]
            if kind == "caption":
                caption = ttk.Label(parent, text=plain(title), wraplength=290)
                self.captions[path] = caption
                grid_at(caption, path, "w")
            else:
                box = ttk.LabelFrame(parent, text=plain(title), padding=5) if title else ttk.Frame(parent)
                grid_at(box, path, "new")
                parents[path] = box
        for index, c in enumerate(controls):
            path = c.path if layout else f"/{index * 2},0,1,1"
            box, path = placements[c.key] if placements else (parents[path.rpartition("/")[0]], path)
            label = button_label(c.label or ("Limit Pokémon by Generation" if c.key == "limitPokemonCheckBox" else c.key))
            var = tk.StringVar()
            if c.kind == "radio":
                if c.group not in groups:
                    groups[c.group] = tk.StringVar()
                var = groups[c.group]
                widget = ttk.Radiobutton(box, text=label, variable=var, value=c.key,
                                         command=lambda key=c.key: self.change(key, 1))
            elif c.kind == "check":
                widget = ttk.Checkbutton(box, text=label, variable=var, onvalue="1", offvalue="0",
                                         command=lambda key=c.key, v=var: self.change(key, v.get()))
            elif c.kind == "choice":
                widget = ttk.Combobox(box, textvariable=var, state="readonly", values=c.choices.splitlines(), width=18)
                widget.bind("<<ComboboxSelected>>", lambda _, key=c.key, w=widget: self.change(key, w.current()))
            elif c.kind in ("slider", "spin-slider"):
                row = ttk.Frame(box)
                grid_at(row, path, "new")
                track = ttk.Frame(row)
                track.pack(side="left", fill="x", expand=True)
                var = tk.IntVar(value=int(c.value))
                widget = tk.Scale(track, from_=int(c.minimum), to=int(c.maximum), resolution=int(c.step),
                                  orient="horizontal", length=160, variable=var,
                                  showvalue=c.kind == "slider",
                                  highlightthickness=0, background=PALETTE["fill"], troughcolor=PALETTE["stripe_a"],
                                  command=lambda value, key=c.key: self.slider_changed(key, value))
                widget.pack(fill="x")
                slider_ticks(track, widget, c)
                if c.kind == "spin-slider":
                    field = ttk.Spinbox(row, from_=int(c.minimum), to=int(c.maximum), increment=int(c.step),
                                        textvariable=var, width=5, state="readonly",
                                        command=lambda key=c.key, v=var: self.change(key, v.get()))
                    field.pack(side="left")
                    ttk.Label(row, text="%").pack(side="left")
                    self.numeric_entries[c.key] = field
            else:
                widget = ttk.Spinbox(box, textvariable=var, from_=int(c.minimum), to=int(c.maximum),
                                     increment=int(c.step), width=6, state="readonly",
                                     command=lambda key=c.key, v=var: self.change(key, v.get()))
            if c.kind not in ("slider", "spin-slider"):
                grid_at(widget, path, "w")
            self.widgets[c.key] = (widget, var)
            widget.bind("<FocusIn>", lambda _, text=c.hint: self.status.set(plain(text).split(". ")[0].rstrip(".") + "." if text else ""))
            widget.bind("<Enter>", lambda _, text=c.hint: self.status.set(plain(text).split(". ")[0].rstrip(".") + "." if text else ""))
            if c.key == "limitPokemonCheckBox":
                self.generation_controls(box, index * 2 + 1)
        if self.reflow:
            self.reflow(self.canvas.winfo_width())
        self.refresh()
        self.canvas.yview_moveto(0)
        self.canvas.xview_moveto(0)

    def slider_changed(self, key, value):
        c = self.session.controls[key]
        if c.enabled == "1" and int(float(value)) != int(c.value):
            self.change(key, int(float(value)))

    def refresh(self):
        tab = self.tabs[self.page.get()]
        if tab not in TOOLS and self.widgets.keys() != {c.key for c in self.session.controls.values() if c.tab == tab}:
            self.show_tab()
            return
        for kind, path, title in self.session.layout.get(tab, ()):
            if kind == "caption" and path in self.captions:
                self.captions[path].configure(text=plain(title))
        for key, (widget, var) in self.widgets.items():
            c = self.session.controls[key]
            if c.kind == "radio":
                if c.value == "1":
                    var.set(key)
            elif c.kind == "choice":
                widget.configure(values=c.choices.splitlines())
                if int(c.value) >= 0:
                    widget.current(int(c.value))
                else:
                    var.set("")
            else:
                var.set(c.value)
            if c.kind in ("slider", "spin-slider"):
                widget.configure(state="normal" if c.enabled == "1" else "disabled")
                if key in self.numeric_entries:
                    self.numeric_entries[key].state(["!disabled" if c.enabled == "1" else "disabled"])
            else:
                widget.state(["!disabled" if c.enabled == "1" else "disabled"])
            if key == "limitPokemonCheckBox":
                for index, (button, choice) in self.limits.items():
                    choice.set(bool(self.session.mask & 1 << index))
                    button.state(["!disabled" if c.value == "1" else "disabled"])
        race = self.session.controls["raceModeCheckBox"].value == "1"
        self.log_button.state(["disabled" if race else "!disabled"])
        if race:
            self.log.set(False)

    def change(self, key, value):
        def update():
            self.session.request("set", key, value)
            self.refresh()
        self.run(update)

    def generation_controls(self, parent, grid_row):
        self.limits = {}
        row = ttk.Frame(parent, padding=(22, 1))
        row.grid(row=grid_row, column=0, sticky="w")
        bits = [*range(1, self.session.generation + 1), RELATIVES_BIT]
        for position, index in enumerate(bits):
            var = tk.BooleanVar()
            name = "Evolutionary Relatives" if index == RELATIVES_BIT else f"Gen {index}"
            button = ttk.Checkbutton(row, text=name, variable=var, command=lambda: self.run(self.set_generations))
            button.grid(row=position // PAGE_COLUMNS, column=position % PAGE_COLUMNS, sticky="w")
            self.limits[index] = button, var

    def set_generations(self):
        mask = sum(1 << i for i, (_, value) in self.limits.items() if value.get())
        try:
            self.session.request("limit", mask)
        finally:
            self.refresh()

    def tool_section(self, label):
        box = ttk.LabelFrame(self.form, text=label, padding=(12, 8))
        box.pack(fill="x", pady=(0, 8))
        return box

    def custom_names(self):
        box = self.tool_section("Custom Names")
        names = self.session.request("names")["names"]
        kind = ttk.Combobox(box, state="readonly", values=[button_label(label) for label in NAME_GROUPS])
        kind.pack(anchor="w")
        kind.current(0)
        for items in names:
            field = tk.Text(box, width=20, height=5, wrap="word", relief="solid", borderwidth=1, background=PALETTE["fill"])
            field.insert("1.0", items)
            field.edit_modified(False)
            def changed(_event, field=field):
                if field.edit_modified():
                    self.names_dirty = True
                    field.edit_modified(False)
            field.bind("<<Modified>>", changed)
            self.name_fields.append(field)
        save = ttk.Button(box, text="Save Names", command=lambda: self.run(self.save_names))
        save.pack(anchor="w", pady=4)
        def list_changed(_event=None):
            for field in self.name_fields:
                field.pack_forget()
            self.name_fields[kind.current()].pack(fill="x", before=save, pady=3)
        kind.bind("<<ComboboxSelected>>", list_changed)
        list_changed()

    def save_names(self):
        self.session.request("setNames", *(field.get("1.0", "end-1c") for field in self.name_fields))
        self.names_dirty = False
        self.status.set("Custom names saved.")

    def presets(self):
        box = self.tool_section("Settings Files")
        for label, load, preset in (("Load Settings or Seed Preset", True, False),
                                    ("Save Settings", False, False), ("Save Seed Preset", False, True)):
            ttk.Button(box, text=label, command=lambda l=load, p=preset: self.run(lambda: self.file(l, p))).pack(anchor="w", pady=2)
        box = self.tool_section("Settings String")
        field = tk.Text(box, height=4, width=35, wrap="char", background=PALETTE["fill"])
        field.pack(fill="x")
        field.insert("1.0", self.session.request("string")["string"][0])
        def apply():
            self.session.request("applyString", field.get("1.0", "end-1c").strip())
            self.status.set("Settings string applied.")
            self.show_tab()
            self.refresh()
        ttk.Button(box, text="Apply String", command=lambda: self.run(apply)).pack(anchor="w", pady=4)

    def batch_options(self):
        box = self.tool_section("Batch Export")
        for label, variable in (("Number of ROMs", self.batch_count), ("First file number", self.batch_start)):
            row = ttk.Frame(box)
            row.pack(anchor="w", pady=3)
            ttk.Label(row, text=label, width=18).pack(side="left")
            ttk.Entry(row, textvariable=variable, width=9).pack(side="left")
        ttk.Button(box, text="Choose Filename and Export", command=lambda: self.run(lambda: self.save(batch=True))).pack(anchor="w", pady=6)

    def get_seed(self):
        value = self.seed.get().strip()
        seed = int(value) if value else secrets.randbits(63)
        if not -(1 << 63) <= seed < 1 << 63:
            raise ValueError("Enter a signed 64-bit seed.")
        return seed

    def file(self, load, preset=False):
        if load:
            path = filedialog.askopenfilename(parent=self.top, title="Load settings or seed preset",
                                             filetypes=[("Randomizer settings and presets", "*.rnqs *.rndp")])
        else:
            ext = ".rndp" if preset else ".rnqs"
            path = filedialog.asksaveasfilename(parent=self.top, title="Save seed preset" if preset else "Save settings",
                                                 defaultextension=ext, filetypes=[("Randomizer file", "*" + ext)])
        if not path:
            return
        seed = self.get_seed() if preset else None
        loaded = self.session.settings_file(path, load=load, seed=seed)
        if loaded is not None or preset:
            self.seed.set(loaded if loaded is not None else seed)
        self.show_tab()
        self.refresh()
        self.status.set(("Loaded " if load else "Saved ") + Path(path).name)

    def save(self, batch=False):
        if self.names_dirty:
            self.save_names()
        race = self.session.request("prepare")["race"] == ["1"]
        if race and batch:
            raise ValueError("Race mode supports individual exports.")
        count, start = 1, 1
        if batch:
            count, start = int(self.batch_count.get()), int(self.batch_start.get())
            if count < 1 or start < 0:
                raise ValueError("Enter a positive ROM count and a nonnegative first file number.")
        path = filedialog.asksaveasfilename(parent=self.top, title="Choose batch filename prefix" if batch else "Save Randomized ROM",
                                            initialdir=str(Path(self.patcher.rom).parent), initialfile=Path(self.patcher.rom).stem + "-randomized.nds",
                                            defaultextension=".nds", confirmoverwrite=False, filetypes=[("Nintendo DS ROM", "*.nds")])
        if not path:
            return
        first = self.get_seed()
        log = self.log.get()
        self.busy = True
        self.top.configure(cursor="watch")
        for button in self.page_buttons:
            button.state(["disabled"])
        self.save_button.state(["disabled"])
        self.status.set(f"Saving {count} ROMs…" if batch else "Saving randomized ROM…")
        def export():
            target = Path(path)
            for i in range(count):
                seed = (first + i + (1 << 63)) % (1 << 64) - (1 << 63)
                dest = target.with_name(f"{target.stem}{start + i}{target.suffix}") if batch else target
                try:
                    output, check = self.session.export(dest, seed, log)
                except (ValueError, OSError) as error:
                    if batch:
                        raise ValueError(f"Saved {i} of {count} ROMs. {error}") from error
                    raise
            return output, check
        def finished(result, error):
            self.top.configure(cursor="")
            for button in self.page_buttons:
                button.state(["!disabled"])
            self.save_button.state(["!disabled"])
            self.busy = False
            self.refresh()
            if error:
                self.status.set(str(error))
                return
            output, check = result
            self.seed.set(first)
            self.result = (self.session.entry, output)
            self.patcher.saved(self.result, None)
            detail = f"Check value {check}" if race else f"Seed {first}"
            self.status.set(f"Saved {count} ROMs starting at {start}. {detail}" if batch else f"Saved {output.name}. {detail}")
        self.patcher.work("Saving randomized ROM…", export, finished)
