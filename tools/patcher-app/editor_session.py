"""Private, headless FVX settings session owned by the patcher's Tk editor."""
import base64
from dataclasses import dataclass
from pathlib import Path
import subprocess
import tempfile
import zipfile

import bps
import bundle


@dataclass(frozen=True)
class Control:
    key: str
    tab: str
    section: str
    kind: str
    label: str
    group: str
    value: str
    enabled: str
    minimum: str
    maximum: str
    choices: str
    hint: str
    step: str
    path: str
    tick_interval: str


class EditorSession:
    def __init__(self, java, jar, entry, data):
        self.entry = entry
        self.temp = tempfile.TemporaryDirectory(prefix="dswt-editor-")
        self.work = Path(self.temp.name)
        self.process = None
        self.controls = {}
        try:
            config = Path.home() / ".dswt" / "randomizer"
            config.mkdir(parents=True, exist_ok=True)
            with zipfile.ZipFile(jar) as engine:
                for resource in engine.namelist():
                    if resource.startswith("data/") and resource.endswith(".txt"):
                        engine.extract(resource, self.work)
            self.rom = self.work / "source.nds"
            self.rom.write_bytes(data)
            self.command = [java, "-Djava.awt.headless=true", "-Xmx850m", f"-Ddswt.config={config}",
                            "-cp", str(jar.resolve()), "com.uprfvx.random.gui.DswtSettings", str(self.rom)]
            self.flags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
            with (self.work / "engine.log").open("wb") as diagnostics:
                self.process = subprocess.Popen(self.command[:1] + [f"-Djava.io.tmpdir={self.work}"] + self.command[1:],
                                                cwd=self.work, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                                stderr=diagnostics, text=True, encoding="utf-8", creationflags=self.flags)
            self.request("state")
        except BaseException:
            self.close()
            raise

    def close(self):
        if self.process:
            self.process.stdin.close()
            try:
                self.process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
            self.process.stdout.close()
        self.temp.cleanup()

    def request(self, operation, *values):
        args = [base64.b64encode(str(v).encode()).decode("ascii") for v in values]
        self.process.stdin.write("\t".join([operation, *args]) + "\n")
        self.process.stdin.flush()
        rows = {}
        controls = {}
        layout = {}
        for line in self.process.stdout:
            kind, *fields = line.rstrip("\r\n").split("\t")
            values = [base64.b64decode(field, validate=True).decode() for field in fields]
            if kind == "ok":
                if "game" in rows:
                    self.name, generation, mask = rows["game"]
                    self.generation, self.mask = int(generation), int(mask)
                    self.controls = controls
                    self.layout = layout
                return rows
            if kind == "error":
                raise ValueError(values[0])
            if kind in ("panel", "caption"):
                tab, path, label = values
                layout.setdefault(tab, []).append((kind, path, label))
            elif kind == "control":
                control = Control(*values)
                controls[control.key] = control
            else:
                rows[kind] = values
        raise ValueError("The randomizer stopped. Check that Java 21 or later is installed and reopen Randomizer.")

    def settings_file(self, path, *, load, seed=None):
        preset = Path(path).suffix.lower() == ".rndp"
        private = self.work / ("seed.rndp" if preset else "settings.rnqs")
        if load:
            private.write_bytes(bundle.read_file(path, 4 * 1024 * 1024, "Randomizer settings"))
            rows = self.request("loadPreset" if preset else "load")
            return rows.get("seed", [None])[0]
        if preset:
            self.request("savePreset", seed)
        else:
            self.request("save")
        # The native save dialog confirms replacement of existing settings files.
        Path(path).write_bytes(private.read_bytes())

    def export(self, destination, seed, log=False):
        race = self.request("prepare")["race"] == ["1"]
        with tempfile.TemporaryDirectory(dir=self.work) as scratch:
            command = self.command[:1] + [f"-Djava.io.tmpdir={scratch}"] + self.command[1:]
            result = subprocess.run([*command, str(seed), str(log and not race).lower()], cwd=self.work,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, creationflags=self.flags)
            if result.returncode:
                raise ValueError("Randomization failed. Check the selected settings and available disk space.")
            cartridge = self.work / "output.nds"
            data = bundle.read_file(cartridge, bps.MAX_FILE, "Randomized ROM")
            header = bundle.cartridge(data)
            if not header or any(header[k] != self.entry[k] for k in ("game_code", "revision")):
                raise ValueError("Randomizer produced an unexpected cartridge.")
            output = bundle.write_new(destination, data, numbered=True)
            cartridge.unlink()
            if log and not race:
                log_file = self.work / "spoiler.log"
                bundle.write_new(str(output) + ".log", log_file.read_bytes(), numbered=True)
                log_file.unlink()
        return output, result.stdout.decode("ascii").strip()
