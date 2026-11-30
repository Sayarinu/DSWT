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
        self.addCleanup(window.root.destroy)
        window.jar = jar
        window.root.update()
        with tempfile.TemporaryDirectory() as temporary, patch("editor_session.Path.home", return_value=Path(temporary)):
            work = Path(temporary)
            with patch.object(window.filedialog, "askopenfilename", return_value=str(rom)):
                window.pick()
            self.wait_for(window, lambda: not window.busy)
            window.selected = window.ITEMS.index("RANDOMIZER")
            window.page = len(window.pages) - 1
            window.press_a()
            window.root.update()
            self.wait_for(window, lambda: not window.busy)
            editor = window.editor
            self.assertIs(editor.top.winfo_toplevel(), window.root)
            self.assertEqual(window.launcher.select(), str(window.random_tab))
            self.assertIn("-Djava.awt.headless=true", editor.session.process.args)
            key = "spCustomRadioButton"
            tab = editor.tabs.index(editor.session.controls[key].tab)
            editor.nav.select(tab)
            window.root.update()
            self.assertTrue(editor.widgets["spComboBox1"][0].instate(["disabled"]))
            editor.widgets[key][0].invoke()
            for index, name in enumerate(("Bulbasaur", "Charmander", "Squirtle"), 1):
                control = editor.widgets[f"spComboBox{index}"][0]
                self.assertFalse(control.instate(["disabled"]))
                control.current(control["values"].index(name))
                control.event_generate("<<ComboboxSelected>>")
                window.root.update()
            window.launcher.select(window.patch_tab)
            window.root.update()
            self.assertTrue(window.on_patcher())
            window.launcher.select(window.random_tab)
            window.root.update()
            self.assertIs(window.editor, editor)
            self.assertEqual(editor.widgets["spComboBox1"][0].get(), "Bulbasaur")
            editor.seed.set("16180339")
            editor.log.set(True)
            for suffix in (".rnqs", ".rndp"):
                path = work / ("options" + suffix)
                with patch("randomizer_window.filedialog.asksaveasfilename", return_value=str(path)):
                    editor.file(False, preset=suffix == ".rndp")
                editor.widgets["spUnchangedRadioButton"][0].invoke()
                if suffix == ".rndp":
                    editor.seed.set("")
                with patch("randomizer_window.filedialog.askopenfilename", return_value=str(path)):
                    editor.file(True)
                self.assertEqual(editor.session.controls[key].value, "1")
                self.assertEqual(editor.widgets["spComboBox1"][0].get(), "Bulbasaur")
            self.assertEqual(editor.seed.get(), "16180339")
            path = work / "play.nds"
            path.write_bytes(b"preserve")
            with patch("randomizer_window.filedialog.asksaveasfilename", return_value=str(path)):
                editor.save_button.invoke()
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
            log = Path(str(output) + ".log").read_text(encoding="utf-8")
            for name in ("Bulbasaur", "Charmander", "Squirtle"):
                self.assertIn(name, log)
            self.assertIn("16180339", log)
            def page(name):
                editor.nav.select(editor.tabs.index(name))
                window.root.update()

            page("General")
            editor.widgets["limitPokemonCheckBox"][0].invoke()
            editor.limits[0][0].invoke()
            self.assertEqual(editor.session.mask, 1)
            editor.widgets["limitPokemonCheckBox"][0].invoke()
            page("Custom names")
            editor.name_fields[0].insert("end", "\nDSWT Trainer")
            window.root.update()
            editor.save_names()
            self.assertIn("DSWT Trainer", editor.session.request("names")["names"][0].splitlines())
            page("Presets & seeds")
            wrong = work / "truncated.rnqs"
            wrong.write_bytes(bytes.fromhex("000000010fffffff"))
            with self.assertRaisesRegex(ValueError, "Incomplete settings file"):
                editor.session.settings_file(wrong, load=True)
            self.assertTrue(editor.session.request("string")["string"][0])

            page("Batch export")
            editor.batch_count.set("2")
            editor.batch_start.set("3")
            with patch("randomizer_window.filedialog.asksaveasfilename", return_value=str(work / "batch.nds")):
                editor.save(batch=True)
                self.wait_for(window, lambda: not editor.busy)
            self.assertIn("Saved 2 ROMs", editor.status.get())
            self.assertIn("Random Seed: 16180339", (work / "batch3.nds.log").read_text())
            self.assertIn("Random Seed: 16180340", (work / "batch4.nds.log").read_text())

            page(editor.session.controls["wpRandomRadioButton"].tab)
            editor.widgets["wpRandomRadioButton"][0].invoke()
            page("General")
            editor.widgets["raceModeCheckBox"][0].invoke()
            self.assertTrue(editor.log_button.instate(["disabled"]))
            with patch("randomizer_window.filedialog.asksaveasfilename", return_value=str(work / "race.nds")):
                editor.save_button.invoke()
                self.wait_for(window, lambda: not editor.busy)
            self.assertRegex(editor.status.get(), r"Check value [0-9a-f]{8}")
            self.assertFalse((work / "race.nds.log").exists())
            process = editor.session.process
            editor.close()
            self.assertEqual(process.poll(), 0)
            self.assertIn("Saved", window.message)
