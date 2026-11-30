"""Build the native launcher's FVX settings bridge and DS handlers from source."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile

from forms import compile_form

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
GUI = Path("com/uprfvx/random/gui")
with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    forms = work / "forms"
    classes = work / "classes"
    classes.mkdir()
    modules = [ROOT / name / "src/main" for name in ("random", "romio", "utils")]
    for name in ("RandomizerGUI", "CPGSelection", "GraphicsPackInfo"):
        compile_form(modules[0] / "java" / GUI / (name + ".form"), forms / GUI / (name + ".java"),
                     "com/uprfvx/random/gui/Bundle")
    subprocess.run(["javac", "--release", "21", "-g:none", "-encoding", "UTF-8", "-d", str(classes),
                    "-sourcepath", os.pathsep.join(str(p) for p in [forms, *(m / "java" for m in modules)]),
                    str(HERE / "DswtCartridge.java"), str(HERE / "DswtSettings.java")], check=True)
    entries = {p.relative_to(classes).as_posix(): p for p in classes.rglob("*.class")}
    for module in modules:
        resources = module / "resources"
        for path in resources.rglob("*"):
            if path.is_file():
                name = path.relative_to(resources).as_posix()
                if path.suffix.lower() == ".dll" or path.name == "pokeImageFRLG_9f.png":
                    continue
                if name.startswith("data/") and name.split("/")[1] not in ("move_names", "trainer_and_mon_names", "type_colors"):
                    continue
                entries[name] = path
    for path in (HERE / "patches").rglob("*.ips"):
        entries["com/uprfvx/romio/patches/" + path.relative_to(HERE / "patches").as_posix()] = path
    entries["cartridges.txt"] = HERE / "cartridges.txt"
    entries["LICENSE.txt"] = ROOT / "LICENSE.txt"
    with zipfile.ZipFile(sys.argv[1], "w") as jar:
        for name, path in sorted(entries.items()):
            jar.writestr(zipfile.ZipInfo(name), path.read_bytes(), zipfile.ZIP_DEFLATED)
