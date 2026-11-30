#!/usr/bin/env python3
"""DSWT patcher: add Wonder Trade to a clean dump of your own supported Pokémon cartridge.

Run without arguments for the window. `--input ROM [--output FILE]` patches from the
command line, and `--self-test` checks the embedded release bundle.
"""

import argparse
import json
from pathlib import Path
import queue
import sys
import threading
import zipfile

MAX_SHORT_LABEL_LINES = 2


FROZEN = getattr(sys, "frozen", False)
HERE = Path(getattr(sys, "_MEIPASS", Path(__file__).resolve().parent))
if not FROZEN:
    sys.path.insert(0, str(HERE.parent / "bps-patch"))
import bps  # noqa: E402
import bundle  # noqa: E402
import randomization
import menu_style as style  # noqa: E402

SAVE_ADVICE = "Back up your save. Match the ROM and save filenames to keep playing."


def default_bundle():
    return HERE / "bundle" if FROZEN else None


def load(bundle_dir):
    if bundle_dir is None:
        raise bundle.BundleError("No release bundle: pass --bundle DIR")
    return bundle.load_manifest(bundle.read_file(Path(bundle_dir) / "manifest.json", bundle.MAX_MANIFEST, "Manifest"))


def identify(manifest, rom_path):
    """Return the manifest entry a ROM would use, or raise BundleError explaining why it cannot."""
    entry, _ = bundle.select(manifest, bundle.read_file(rom_path, bps.MAX_FILE, "ROM"), allow_patched=True)
    return entry


def self_test(bundle_dir):
    """Check the manifest and that every patch matches it and walks cleanly."""
    manifest = load(bundle_dir)
    if FROZEN:
        try:
            with zipfile.ZipFile(HERE / "dswt-randomizer.jar") as jar:
                if not all(jar.read(name) for name in ("DswtRandomizer.class", "cartridges.txt",
                        "com/dabomstew/pkrandom/newgui/DswtSettings.class")):
                    raise ValueError("Incomplete randomizer")
        except (OSError, KeyError, zipfile.BadZipFile) as error:
            raise ValueError("Randomizer missing or damaged") from error
    for entry in manifest["entries"]:
        patch = bundle.read_file(Path(bundle_dir) / entry["patch"]["file"], bps.MAX_PATCH, "Patch")
        if len(patch) != entry["patch"]["size"] or bundle.sha256(patch) != entry["patch"]["sha256"]:
            raise bundle.BundleError(f"{entry['patch']['file']} does not match the manifest")
        report = bps.walk(patch)
        if report["target"]["crc32"] != entry["output"]["crc32"]:
            raise bundle.BundleError(f"{entry['patch']['file']} does not produce the recorded output")
    try:
        import tkinter  # noqa: F401 - a build without Tk would only offer the command line
        window = True
    except ImportError:
        window = False
    return {"version": manifest["version"], "variants": [entry["variant"] for entry in manifest["entries"]],
            "window": window}


class Window:
    """A DS-style menu: choose a ROM, see what it is, save the patched copy.

    Everything is drawn on a 256x192 canvas scaled by a whole number, using the
    original font and frames in menu_style. Arrow keys move the cursor; Enter, Z
    or Space is A; Escape, X or Backspace is B; the mouse works too.
    """

    ITEMS = ("Choose ROM", "Save Patched ROM", "Randomizer", "Quick Settings", "Help", "Exit")
    DEFAULT_SIZE = (1000, 800)
    ROW_HEIGHT = 14
    MENU = (128, 22, 124, 114)       # x, y, width, height of the menu panel
    INFO = (4, 22, 120, 114)
    MESSAGE = (4, 140, 248, 48)
    TEXT_WIDTH = MESSAGE[2] - 40  # leaves room for the page arrow

    def __init__(self, bundle_dir):
        import tkinter as tk
        from tkinter import filedialog, ttk
        import launcher_style
        _dpi_aware()
        self.filedialog = filedialog
        self.bundle_dir = bundle_dir
        self.manifest = load(bundle_dir)
        self.results = queue.Queue()
        self.editor = None
        self.options = set()
        self.settings_open = False
        self.jar = HERE / "dswt-randomizer.jar"
        self.rom = self.entry = self.shown = None
        self.outcome = "Waiting"
        self.selected, self.busy, self.pages, self.page, self.kind = 0, False, [[""]], 0, "text"
        self.root = tk.Tk()
        self.root.title(f"DSWT Patcher {self.manifest['version']}")
        self.scale = max(1, min(2, (self.root.winfo_screenwidth() - 24) // style.SCREEN[0],
                                (self.root.winfo_screenheight() - 64) // style.SCREEN[1]))
        width, height = (side * self.scale for side in style.SCREEN)
        launcher_style.configure(self.root)
        tabs = tk.Frame(self.root, background=style.PALETTE["stripe_a"])
        tabs.pack(fill="x")
        self.active_tab = tk.StringVar(value="Patcher")
        self.patch_button, self.random_button = (
            ttk.Radiobutton(tabs, text=name, value=name, variable=self.active_tab,
                            style="Launcher.Toolbutton", command=self.tab_changed)
            for name in ("Patcher", "Randomizer"))
        for column, button in enumerate((self.patch_button, self.random_button)):
            tabs.columnconfigure(column, weight=1, uniform="launcher")
            button.grid(row=0, column=column, sticky="ew")
        self.random_button.state(["disabled"])
        content = tk.Frame(self.root)
        content.pack(fill="both", expand=True)
        self.patch_tab = tk.Frame(content, bg=style.PALETTE["stripe_a"])
        self.random_tab = tk.Frame(content, bg=style.PALETTE["stripe_a"])
        self.patch_tab.pack(fill="both", expand=True)
        self.root.protocol("WM_DELETE_WINDOW", self.close)
        self.canvas = tk.Canvas(self.patch_tab, width=width, height=height, highlightthickness=0, bd=0,
                                background=style.PALETTE["stripe_a"])
        self.canvas.pack(fill="both", expand=True)
        self.origin = (0, 0)
        self.canvas.bind("<Configure>", self.fit_canvas)
        self.waiting = ttk.Label(self.random_tab, text="Opening randomizer…", padding=12)
        self.root.update_idletasks()
        default_width, default_height = self.DEFAULT_SIZE
        self.root.geometry(f"{default_width}x{default_height}")
        self.root.minsize(min(width, 400), min(height, 340))
        for keys, action in ((("<Up>", "<KP_Up>"), lambda: self.move(-1)), (("<Down>", "<KP_Down>"), lambda: self.move(1)),
                             (("<Return>", "<KP_Enter>", "<z>", "<space>"), self.press_a),
                             (("<Escape>", "<x>", "<BackSpace>"), self.press_b)):
            for key in keys:
                self.root.bind(key, lambda event, action=action: action() if self.on_patcher() and event.widget in (self.root, self.canvas) else None)
        self.canvas.bind("<Motion>", self.hover)
        self.canvas.bind("<Button-1>", self.click)
        self.canvas.focus_set()
        self.say("Choose your ROM.")

    # State --------------------------------------------------------------------------------
    @property
    def items(self):
        return (*randomization.OPTIONS, "Back") if self.settings_open else self.ITEMS

    def enabled(self, index):
        return not (self.items[index] in ("Save Patched ROM", "Randomizer", "Quick Settings") and self.entry is None)

    def say(self, text, kind="text"):
        self.pages, self.page, self.kind = style.pages(text, self.TEXT_WIDTH), 0, kind
        self.draw()

    @property
    def message(self):
        return " ".join(line for page in self.pages for line in page)

    def move(self, step):
        if self.busy:
            return
        self.selected = (self.selected + step) % len(self.items)
        self.draw()

    def press_a(self):
        if self.busy:
            return
        if self.page + 1 < len(self.pages):
            self.page += 1
            self.draw()
            return
        if not self.enabled(self.selected):
            self.say("Choose a ROM first.")
            return
        item = self.items[self.selected]
        if self.settings_open:
            if item == "Back":
                self.press_b()
                return
            value = randomization.OPTIONS[item]
            self.options.symmetric_difference_update({value})
            self.say(f"{item} {'on' if value in self.options else 'off'}.")
            return
        actions = {"Choose ROM": self.pick, "Save Patched ROM": self.save, "Randomizer": self.settings,
                   "Quick Settings": self.settings, "Help": self.help, "Exit": self.close}
        actions[item]()

    def settings(self):
        if not randomization.supported(self.jar, self.entry):
            self.say("Randomization unavailable. Save a patch-only ROM.")
            return
        if self.items[self.selected] == "Randomizer":
            self.random_button.invoke()
        else:
            self.settings_open, self.selected = True, 0
            self.say("Select settings. Choose Back to finish.")

    def on_patcher(self):
        return self.active_tab.get() == "Patcher"

    def tab_changed(self):
        if self.busy:
            return
        if self.on_patcher():
            self.random_tab.pack_forget()
            self.patch_tab.pack(fill="both", expand=True)
            self.canvas.focus_set()
            return
        self.patch_tab.pack_forget()
        self.random_tab.pack(fill="both", expand=True)
        if self.editor is None:
            if not self.entry:
                self.patch_button.invoke()
                return
            self.waiting.pack(expand=True)
            self.work("Opening randomizer...", lambda: randomization.open_editor(
                self.bundle_dir, self.rom, self.jar), self.editor_ready)

    def editor_ready(self, session, error):
        self.waiting.pack_forget()
        if error:
            self.patch_button.invoke()
            self.say(str(error), "error")
            return
        from randomizer_window import RandomizerTab
        try:
            self.editor = RandomizerTab(self, session)
        except Exception:
            session.close()
            raise
        self.say("Choose your randomizer settings.")

    def close(self):
        if self.busy:
            return
        if self.editor:
            self.editor.close()
        self.root.destroy()

    def press_b(self):
        if self.settings_open:
            self.settings_open, self.selected = False, self.ITEMS.index("Save Patched ROM")
            self.say("Ready to randomize." if self.options else "Ready to patch.")
        elif self.page + 1 < len(self.pages):
            self.press_a()
        elif not self.busy:
            self.selected = len(self.ITEMS) - 1
            self.draw()

    def fit_canvas(self, event):
        width, height = style.SCREEN
        self.scale = min(event.width / width, event.height / height)
        self.origin = ((event.width - width * self.scale) / 2, (event.height - height * self.scale) / 2)
        self.draw()

    def item_at(self, x, y):
        x = int((x - self.origin[0]) // self.scale)
        y = int((y - self.origin[1]) // self.scale)
        left, top, width, _ = self.MENU
        index = (y - top - 6) // self.ROW_HEIGHT
        if left <= x < left + width and 0 <= index < len(self.items) and y >= top + 6:
            return index
        return None

    def hover(self, event):
        index = self.item_at(event.x, event.y)
        if index is not None and index != self.selected and not self.busy:
            self.selected = index
            self.draw()

    def click(self, event):
        index = self.item_at(event.x, event.y)
        if index is not None:  # a menu choice acts at once, even mid-message
            self.selected, self.page = index, len(self.pages) - 1
            self.press_a()
        elif self.page + 1 < len(self.pages):
            self.press_a()

    # Work ---------------------------------------------------------------------------------
    def work(self, text, task, finish):
        """Run task off the UI thread; finish(result, error) runs back on it."""
        self.busy = True
        (self.random_button if self.on_patcher() else self.patch_button).state(["disabled"])
        self.say(text)

        def run():
            try:
                self.results.put((finish, task(), None))
            except (OSError, ValueError) as error:
                self.results.put((finish, None, error))
        threading.Thread(target=run, daemon=True).start()
        self.root.after(50, self.poll)

    def poll(self):
        try:
            finish, result, error = self.results.get_nowait()
        except queue.Empty:
            self.root.after(50, self.poll)
            return
        self.busy = False
        self.patch_button.state(["!disabled"])
        if self.entry and randomization.supported(self.jar, self.entry):
            self.random_button.state(["!disabled"])
        finish(result, error)

    def pick(self):
        path = self.filedialog.askopenfilename(title="Choose your Pokémon ROM",
                                               filetypes=[("Nintendo DS ROM", "*.nds"), ("All files", "*")])
        if not path:
            return
        if self.editor:
            self.editor.close()
        self.random_button.state(["disabled"])
        self.options.clear()
        self.rom = self.entry = None
        self.shown, self.outcome = path, "Checking..."
        self.work("Checking your ROM...", lambda: identify(self.manifest, path),
                  lambda entry, error: self.identified(path, entry, error))

    def identified(self, path, entry, error):
        if error:
            self.selected, self.outcome = 0, "Refused"
            self.say(str(error), "error")
            return
        self.rom, self.entry, self.selected, self.outcome = path, entry, 1, "Ready"
        self.random_button.state(["!disabled" if randomization.supported(self.jar, entry) else "disabled"])
        self.say("Save your ROM or choose randomizer settings.")

    def save(self):
        suggestion = bundle.default_output(self.rom)
        output = self.filedialog.asksaveasfilename(title="Save the patched ROM", initialdir=str(suggestion.parent),
                                                   initialfile=suggestion.name, defaultextension=".nds",
                                                   confirmoverwrite=False, filetypes=[("Nintendo DS ROM", "*.nds")])
        if not output:
            return
        self.work("Saving ROM...",
                  lambda: randomization.save(self.bundle_dir, self.rom, output, self.options, self.jar), self.saved)

    def saved(self, result, error):
        if error:
            self.say(str(error), "error")
            return
        self.selected, self.outcome = len(self.ITEMS) - 1, "Patched"
        self.say(f"Saved {Path(result[1]).name}", "done")

    def help(self):
        self.say(f"Choose a ROM, then save. Randomizer settings are optional.\n\n{SAVE_ADVICE}")

    # Drawing ------------------------------------------------------------------------------
    def rect(self, x, y, width, height, colour):
        s = self.scale
        colour = style.PALETTE.get(colour, colour)
        self.drawn.append((x, y, width, height, colour))
        ox, oy = self.origin
        self.canvas.create_rectangle(round(ox + x*s), round(oy + y*s), round(ox + (x+width)*s),
                                     round(oy + (y+height)*s), fill=colour, width=0)

    def snapshot(self, path, scale=3):
        """Write exactly what is drawn as a PNG, for review without a screenshot."""
        import tkinter as tk
        width, height = style.SCREEN
        image = tk.PhotoImage(master=self.root, width=width * scale, height=height * scale)
        for x, y, w, h, colour in self.drawn:
            image.put(colour, to=(x * scale, y * scale, (x + w) * scale, (y + h) * scale))
        image.write(str(path), format="png")

    def text(self, text, x, y, colour="text", shadow="shadow"):
        for run_x, run_y, length in style.text_runs(text, x + 1, y + 1):
            self.rect(run_x, run_y, length, 1, shadow)
        for run_x, run_y, length in style.text_runs(text, x, y):
            self.rect(run_x, run_y, length, 1, colour)

    def panel(self, box, border="border"):
        for x, y, width, height, colour in style.frame(*box, border):
            self.rect(x, y, width, height, colour)

    def draw(self):
        self.canvas.delete("all")
        width, height = style.SCREEN
        self.drawn = []
        self.rect(0, 0, width, height, "stripe_a")
        for y in range(16, height):  # diagonal stripes, drawn as runs so every pixel stays square
            for start in range((-y) % 16 - 16, width, 16):  # pixels where (x + y) % 16 < 8
                left, right = max(start, 0), min(start + 8, width)
                if right > left:
                    self.rect(left, y, right - left, 1, "stripe_b")
        self.rect(0, 0, width, 16, "title")
        self.text("DSWT PATCHER", 6, 4, "title_text", "title_shadow")
        version = f"v{self.manifest['version']}"
        self.text(version, width - 6 - style.measure(version), 4, "title_text", "title_shadow")

        self.panel(self.INFO)
        x, y = self.INFO[0] + 8, self.INFO[1] + 8
        inner = self.INFO[2] - 16
        self.text("ROM", x, y, "label")
        name = style.wrap(Path(self.shown).name if self.shown else "None chosen", inner)
        for index, line in enumerate(name[:2]):
            self.text(line if index == 0 or len(name) <= MAX_SHORT_LABEL_LINES else line[:-3] + "...", x, y + 11 + 10 * index)
        self.text("VERSION", x, y + 38, "label")
        # The game on one line and its version on the next, such as "HeartGold" and "USA Rev 0".
        game = bundle.GAMES[self.entry["game_code"][:3]].removeprefix("Pokémon ") if self.entry else "-"
        self.text(game, x, y + 49)
        self.text(self.entry["name"] if self.entry else "", x, y + 59)
        self.text("STATUS", x, y + 74, "label")
        self.text(self.outcome, x, y + 85, {"Refused": "error", "Patched": "done"}.get(self.outcome, "text"))

        self.panel(self.MENU)
        left, top = self.MENU[0], self.MENU[1]
        for index, item in enumerate(self.items):
            item_y = top + 9 + self.ROW_HEIGHT * index
            colours = ("text", "shadow") if self.enabled(index) else ("dim", "dim_shadow")
            if self.settings_open and randomization.OPTIONS.get(item) in self.options:
                item = "+" + item
            self.text(item, left + 18, item_y, *colours)
            if index == self.selected and not self.busy:
                for run_x, run_y, length in style.cursor(left + 9, item_y):
                    self.rect(run_x, run_y, length, 1, "cursor")

        self.panel(self.MESSAGE, "message_border")
        colour = {"error": "error", "done": "done"}.get(self.kind, "text")
        for index, line in enumerate(self.pages[self.page]):
            self.text(line, self.MESSAGE[0] + 12, self.MESSAGE[1] + 12 + 16 * index, colour)
        if self.page + 1 < len(self.pages):
            for run_x, run_y, length in style.more_arrow(self.MESSAGE[0] + self.MESSAGE[2] - 18, self.MESSAGE[1] + 34):
                self.rect(run_x, run_y, length, 1, "cursor")

    def run(self):
        self.root.mainloop()


def _dpi_aware():
    """Let Windows draw the pixels crisply instead of stretching a blurry bitmap."""
    if sys.platform == "win32":
        try:
            import ctypes
            ctypes.windll.shcore.SetProcessDpiAwareness(1)
        except (AttributeError, OSError):
            pass


def report(text, window=False):
    """Print, or show a dialog when a windowed build has no console to print to."""
    if sys.stderr is not None:
        print(text, file=sys.stderr)
    elif window:
        try:
            import tkinter
            from tkinter import messagebox
            tkinter.Tk().withdraw()
            messagebox.showerror("DSWT Patcher", text)
        except Exception:  # noqa: BLE001 - nothing else can report this
            pass


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--bundle", type=Path, default=default_bundle(), help=argparse.SUPPRESS if FROZEN else
                        "release bundle directory holding manifest.json and the patches")
    parser.add_argument("--input", type=Path, help="ROM to patch; omit to open the window")
    parser.add_argument("--output", type=Path, help="new file to write (default: beside the input)")
    parser.add_argument("--self-test", action="store_true", help="check the release bundle and exit")
    args = parser.parse_args(argv)
    if args.output and not args.input:
        parser.error("--output needs --input")
    window = not (args.self_test or args.input)
    try:
        if args.self_test:
            result = json.dumps(self_test(args.bundle))
        elif args.input:
            entry, output = bundle.patch_file(args.bundle, args.input, args.output)
            result = f"Patched {bundle.title(entry)}: {output}\n{SAVE_ADVICE}"
        else:
            Window(args.bundle).run()
            return 0
    except (OSError, ValueError) as error:
        report(f"DSWT patcher: {error}", window)
        return 1
    except KeyboardInterrupt:
        report("Patching interrupted.")
        return 130
    if sys.stdout is not None:
        print(result)
    return 0


if __name__ == "__main__":
    sys.exit(main())
