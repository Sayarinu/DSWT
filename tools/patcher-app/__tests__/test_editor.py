"""Exercise the native editor using a local release bundle, patched cartridge and built jar."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE))
import dswt_patcher

FIXTURES = ("DSWT_TEST_BUNDLE", "DSWT_TEST_ROM", "DSWT_TEST_RANDOMIZER")


@unittest.skipUnless(all(os.environ.get(key) for key in FIXTURES) and os.environ.get("DSWT_TEST_WINDOW"),
                     "set DSWT_TEST_WINDOW and provide the local release bundle, DSWT ROM and engine")
class EditorTests(unittest.TestCase):
    def wait_for(self, window, condition):
        deadline = time.monotonic() + 90
        while not condition():
            window.root.update()
            if time.monotonic() > deadline:
                self.fail("Timed out waiting for the patcher: " + window.message)
            time.sleep(0.02)

    def test_patchers_native_settings_drive_the_export(self):
        bundle, rom, jar = (Path(os.environ[key]) for key in FIXTURES)
        window = dswt_patcher.Window(bundle)
        self.addCleanup(lambda: window.root.destroy() if window.root.tk.call("info", "commands", ".") else None)
        window.editor_jar = jar
        window.root.update()
        size = lambda: (window.root.winfo_width(), window.root.winfo_height())
        opening_size = size()
        self.assertEqual(window.root.resizable(), (1, 1))
        self.assertEqual(opening_size, (1000, 800))
        with tempfile.TemporaryDirectory() as temporary, patch("editor_session.Path.home", return_value=Path(temporary)):
            work = Path(temporary)
            def menu(label):
                index = window.ITEMS.index(label)
                x = window.origin[0] + (window.MENU[0] + 25) * window.scale
                y = window.origin[1] + (window.MENU[1] + 10 + window.ROW_HEIGHT*index) * window.scale
                window.canvas.event_generate("<Button-1>", x=round(x), y=round(y))
                window.root.update()

            menu("Help")
            self.assertIn("Back up your save", window.message)
            with patch.object(window.filedialog, "askopenfilename", return_value=str(rom)):
                menu("Choose ROM")
            self.wait_for(window, lambda: not window.busy)
            with patch.object(window.filedialog, "asksaveasfilename", return_value=str(work / "plain.nds")):
                menu("Save Patched ROM")
                self.wait_for(window, lambda: not window.busy)
            self.assertEqual((work / "plain.nds").stat().st_size, rom.stat().st_size)
            menu("Randomizer")
            self.wait_for(window, lambda: not window.busy)
            editor = window.editor
            self.assertIs(editor.top.winfo_toplevel(), window.root)
            self.assertFalse(window.on_patcher())
            self.assertLessEqual(abs(window.patch_button.winfo_width()-window.random_button.winfo_width()), 1)
            self.assertIn("-Djava.awt.headless=true", editor.session.process.args)
            key = "spCustomRadioButton"
            self.assertEqual(size(), opening_size)
            def click(widget):
                window.root.update()
                if str(widget).startswith(str(editor.form) + "."):
                    y = widget.winfo_rooty() - editor.form.winfo_rooty()
                    editor.canvas.yview_moveto(max(0, y - 4) / editor.form.winfo_height())
                    window.root.update()
                x, y = widget.winfo_width() // 2, widget.winfo_height() // 2
                self.assertIs(window.root.winfo_containing(widget.winfo_rootx()+x, widget.winfo_rooty()+y), widget)
                for event in ("<ButtonPress-1>", "<ButtonRelease-1>"):
                    widget.event_generate(event, x=x, y=y)
                window.root.update()

            def page(name):
                click(editor.page_buttons[editor.tabs.index(name)])
                self.assertEqual(editor.tabs[editor.page.get()], name)

            def action(text):
                def children(parent):
                    for child in parent.winfo_children():
                        yield child
                        yield from children(child)
                click(next(w for w in children(editor.form) if w.winfo_class()=="TButton" and w.cget("text")==text))

            positions = [(w.winfo_x(), w.winfo_y(), w.winfo_width()) for w in editor.page_buttons]
            for name in editor.tabs:
                page(name)
                self.assertEqual(size(), opening_size)
                self.assertEqual([(w.winfo_x(), w.winfo_y(), w.winfo_width()) for w in editor.page_buttons], positions)
            page("Wild Pokemon")
            catch = editor.widgets["wpSetMinimumCatchRateCheckBox"][0]
            catch_slider = editor.widgets["wpSetMinimumCatchRateSlider"][0]
            self.assertIs(catch.master, catch_slider.master.master.master)
            click(catch)
            catch_slider.set(4)
            window.root.update()
            self.assertEqual(editor.session.controls["wpSetMinimumCatchRateSlider"].value, "4")
            ticks = next(w for w in catch_slider.master.winfo_children() if w.winfo_class() == "Canvas")
            tick_text = [ticks.itemcget(i, "text") for i in ticks.find_all() if ticks.type(i) == "text"]
            self.assertEqual(tick_text, ["1", "2", "3", "4", "5"])
            self.assertLessEqual(catch.winfo_rooty() + catch.winfo_height(), catch_slider.winfo_rooty())
            window.root.geometry("480x600")
            window.root.update()
            left = editor.widgets["wpZoneGameRadioButton"][0]
            right = editor.widgets["wpRandomizeHeldItemsCheckBox"][0]
            self.assertLess(left.winfo_rooty(), right.winfo_rooty())
            self.assertLessEqual(editor.form.winfo_reqwidth(), editor.canvas.winfo_width())
            window.root.geometry("1000x800")
            window.root.update()
            self.assertLess(left.winfo_rootx(), right.winfo_rootx())
            click(catch)
            for prefix, mode in (("pms", "pmsRandomCompletelyRadioButton"), ("tm", "tmRandomRadioButton"),
                                 ("mt", "mtRandomRadioButton")):
                if mode not in editor.session.controls:
                    continue
                page(editor.session.controls[mode].tab)
                click(editor.widgets[mode][0])
                click(editor.widgets[prefix + "ForceGoodDamagingCheckBox"][0])
                slider = prefix + "ForceGoodDamagingSpinSlider"
                widget = editor.widgets[slider][0]
                start = int(widget.get())
                self.assertEqual(widget.winfo_class(), "Scale")
                widget.set(start + 10)
                window.root.update()
                self.assertEqual(int(editor.session.controls[slider].value), start + 10)
                editor.numeric_entries[slider].event_generate("<<Decrement>>")
                window.root.update()
                self.assertEqual(int(widget.get()), start + 9)
                click(editor.widgets[prefix + "UnchangedRadioButton"][0])
            page(editor.session.controls[key].tab)
            self.assertTrue(editor.widgets["spComboBox1"][0].instate(["disabled"]))
            click(editor.widgets[key][0])
            for index, name in enumerate(("Bulbasaur", "Charmander", "Squirtle"), 1):
                control = editor.widgets[f"spComboBox{index}"][0]
                self.assertFalse(control.instate(["disabled"]))
                # Gen IV cartridges store species names in capitals, Gen V in title case.
                control.current([value.casefold() for value in control["values"]].index(name.casefold()))
                control.event_generate("<<ComboboxSelected>>")
                window.root.update()
            window.root.geometry("720x560")
            window.root.update()
            click(window.patch_button)
            window.root.update()
            self.assertTrue(window.on_patcher())
            self.assertEqual(size(), (720, 560))
            click(window.random_button)
            window.root.update()
            self.assertEqual(size(), (720, 560))
            window.root.geometry(f"{opening_size[0]}x{opening_size[1]}")
            window.root.update()
            self.assertIs(window.editor, editor)
            self.assertEqual(editor.widgets["spComboBox1"][0].get().casefold(), "bulbasaur")
            hm = next(c for c in editor.session.controls.values() if c.label == "Forgettable HMs")
            page(hm.tab)
            self.assertEqual(hm.value, "0")
            click(editor.widgets[hm.key][0])
            editor.seed.set("16180339")
            click(editor.log_button)
            for suffix in (".rnqs", ".rndp"):
                path = work / ("options" + suffix)
                page("Presets & Seeds")
                with patch("randomizer_window.filedialog.asksaveasfilename", return_value=str(path)):
                    action("Save Seed Preset" if suffix == ".rndp" else "Save Settings")
                page(editor.session.controls[key].tab)
                click(editor.widgets["spUnchangedRadioButton"][0])
                page("Presets & Seeds")
                if suffix == ".rndp":
                    editor.seed.set("")
                with patch("randomizer_window.filedialog.askopenfilename", return_value=str(path)):
                    action("Load Settings or Seed Preset")
                action("Apply String")
                page(editor.session.controls[key].tab)
                self.assertEqual(editor.session.controls[key].value, "1")
                self.assertEqual(editor.widgets["spComboBox1"][0].get().casefold(), "bulbasaur")
            self.assertEqual(editor.seed.get(), "16180339")
            path = work / "play.nds"
            path.write_bytes(b"preserve")
            with patch("randomizer_window.filedialog.asksaveasfilename", return_value=str(path)):
                click(editor.save_button)
                self.wait_for(window, lambda: not editor.busy)
            self.assertIsNotNone(editor.result, editor.status.get())
            output = editor.result[1]
            self.assertNotEqual(output, path)
            self.assertEqual(path.read_bytes(), b"preserve")
            reader = HERE.parent / "randomizer/__tests__/ReadStarters.java"
            readback = subprocess.run(["java", "-Djava.awt.headless=true", f"-Djava.io.tmpdir={work}",
                                       "-cp", str(jar.resolve()), str(reader), str(output)], cwd=work,
                                      check=True, capture_output=True, text=True)
            self.assertEqual(readback.stdout.strip().splitlines()[-1], "1,4,7")
            hm_reader = reader.with_name("ReadForgettableHMs.java")
            for cartridge, enabled in ((work / "plain.nds", "false"), (output, "true")):
                subprocess.run(["java", "-Djava.awt.headless=true", f"-Djava.io.tmpdir={work}",
                                "-cp", str(jar.resolve()), str(hm_reader), str(cartridge), enabled],
                               cwd=work, check=True, capture_output=True, text=True)
            log = Path(str(output) + ".log").read_text(encoding="utf-8").casefold()
            for name in ("bulbasaur", "charmander", "squirtle"):
                self.assertIn(name, log)
            self.assertIn("16180339", log)
            page("General")
            click(editor.widgets["limitPokemonCheckBox"][0])
            original_mask = editor.session.mask
            click(editor.limits[1][0])
            self.assertEqual(editor.session.mask, original_mask ^ 2)
            click(editor.widgets["limitPokemonCheckBox"][0])
            page("Custom Names")
            editor.name_fields[0].insert("end", "\nDSWT Trainer")
            window.root.update()
            action("Save Names")
            self.assertIn("DSWT Trainer", editor.session.request("names")["names"][0].splitlines())
            page("Presets & Seeds")
            wrong = work / "truncated.rnqs"
            wrong.write_bytes(bytes.fromhex("000000010fffffff"))
            with self.assertRaisesRegex(ValueError, "Incomplete settings file"):
                editor.session.settings_file(wrong, load=True)
            self.assertTrue(editor.session.request("string")["string"][0])

            page("Batch Export")
            editor.batch_count.set("2")
            editor.batch_start.set("3")
            with patch("randomizer_window.filedialog.asksaveasfilename", return_value=str(work / "batch.nds")):
                action("Choose Filename and Export")
                self.wait_for(window, lambda: not editor.busy)
            self.assertIn("Saved 2 ROMs", editor.status.get())
            self.assertIn("Random seed: 16180339", (work / "batch3.nds.log").read_text())
            self.assertIn("Random seed: 16180340", (work / "batch4.nds.log").read_text())

            page(editor.session.controls["wpRandomizeWildPokemonCheckBox"].tab)
            click(editor.widgets["wpRandomizeWildPokemonCheckBox"][0])
            page("General")
            click(editor.widgets["raceModeCheckBox"][0])
            self.assertTrue(editor.log_button.instate(["disabled"]))
            with patch("randomizer_window.filedialog.asksaveasfilename", return_value=str(work / "race.nds")):
                click(editor.save_button)
                self.wait_for(window, lambda: not editor.busy)
            self.assertRegex(editor.status.get(), r"Check value [0-9a-f]{8}")
            self.assertFalse((work / "race.nds.log").exists())
            process = editor.session.process
            click(window.patch_button)
            window.root.update()
            self.assertIn("Saved", window.message)
            menu("Exit")
            self.assertEqual(process.poll(), 0)
