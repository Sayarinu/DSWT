"""Build UPR ZX with the DSWT sources and package its complete corresponding source."""
import hashlib
from io import BytesIO
import os
from pathlib import Path
import shutil
import subprocess
import sys
import urllib.request
import zipfile

REVISION = "7f00eb866ed35c8fe3963f078b6a2e0979dc2b8c"  # UPR ZX 4.6.1
SOURCE_SHA256 = "7ec3214e6ca7b89dfb8d6a988021f11afc5326e32ce950503c42b9fc40a50ff1"
URL = f"https://codeload.github.com/Ajarmar/universal-pokemon-randomizer-zx/zip/{REVISION}"
CUSTOMIZATIONS = Path(__file__).resolve().parents[1] / "randomizer"


def build(work, source=None):
    if source is None:
        source = work / "randomizer-source.zip"
        urllib.request.urlretrieve(URL, source)
    if hashlib.sha256(source.read_bytes()).hexdigest() != SOURCE_SHA256:
        raise ValueError("Randomizer source checksum mismatch")
    with zipfile.ZipFile(source) as archive:
        archive.extractall(work)
    root = work / f"universal-pokemon-randomizer-zx-{REVISION}"
    for patch in sorted((CUSTOMIZATIONS / "patches").glob("*.patch")):
        subprocess.run(["git", "apply", "--no-index", "--whitespace=nowarn", str(patch)], cwd=root, check=True,
                       env={**os.environ, "GIT_CEILING_DIRECTORIES": str(work.resolve())})
    shutil.copytree(CUSTOMIZATIONS / "dswt", root / "dswt", ignore=shutil.ignore_patterns("__pycache__"))
    contents = BytesIO()
    with zipfile.ZipFile(contents, "w") as archive:
        for path in sorted(root.rglob("*")):
            if path.is_file():
                name = "dswt-randomizer/" + path.relative_to(root).as_posix()
                archive.writestr(zipfile.ZipInfo(name), path.read_bytes(), zipfile.ZIP_DEFLATED)
    jar = work / "dswt-randomizer.jar"
    subprocess.run([sys.executable, str(root / "dswt/build.py"), str(jar)], check=True)
    return jar, {"source/dswt-randomizer.zip": contents.getvalue(),
                 "licenses/dswt-randomizer.txt": (root / "LICENSE.txt").read_bytes()}
