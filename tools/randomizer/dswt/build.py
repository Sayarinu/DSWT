"""Build the DSWT randomizer and editor with a JDK and the Python standard library."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile
from forms import compile_form

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as temporary:
    classes = Path(temporary)
    forms = classes / "forms"
    sources = []
    for form in sorted((ROOT / "src").rglob("*.form")):
        source = forms / form.relative_to(ROOT / "src").with_suffix(".java")
        compile_form(form, source)
        sources.append(str(source))
    subprocess.run(["javac", "--release", "11", "-g:none", "-encoding", "UTF-8", "-d", str(classes),
                    "-sourcepath", str(forms) + os.pathsep + "src",
                    "dswt/DswtRandomizer.java", "dswt/DswtCartridge.java", "dswt/DswtSettings.java", *sources], cwd=ROOT, check=True)
    entries = {path.relative_to(classes).as_posix(): path for path in classes.rglob("*.class")}
    for path in (ROOT / "src").rglob("*"):
        if path.is_file() and path.suffix not in {".java", ".form"}:
            entries[path.relative_to(ROOT / "src").as_posix()] = path
    resources = ROOT / "dswt/resources"
    for path in resources.rglob("*"):
        if path.is_file():
            entries[path.relative_to(resources).as_posix()] = path
    entries["cartridges.txt"] = ROOT / "dswt/cartridges.txt"
    entries["LICENSE.txt"] = ROOT / "LICENSE.txt"
    with zipfile.ZipFile(sys.argv[1], "w") as jar:
        jar.writestr(zipfile.ZipInfo("META-INF/MANIFEST.MF"),
                     b"Manifest-Version: 1.0\r\nMain-Class: DswtRandomizer\r\nImplementation-Version: 4.6.1-dswt.2\r\n\r\n")
        for name, path in sorted(entries.items()):
            jar.writestr(zipfile.ZipInfo(name), path.read_bytes(), zipfile.ZIP_DEFLATED)
