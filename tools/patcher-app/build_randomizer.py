"""Build the pinned FVX randomizer and package its corresponding source."""
import hashlib
from io import BytesIO
import os
from pathlib import Path
import shutil
import subprocess
import sys
import urllib.request
import zipfile

CUSTOMIZATIONS = Path(__file__).resolve().parents[1] / "randomizer"
REVISION = "b470329a88da10e35043003ed85ba7908b5f14a6"  # FVX 1.6.3
SOURCE_SHA256 = "5df1e00be900f71922b7cddcabc6895b7e799b5003f4bcea1ec78043491cde27"


def build(work, source=None):
    if source is None:
        source = work / "fvx-source.zip"
        urllib.request.urlretrieve(
            f"https://codeload.github.com/upr-fvx/universal-pokemon-randomizer-fvx/zip/{REVISION}", source)
    if hashlib.sha256(source.read_bytes()).hexdigest() != SOURCE_SHA256:
        raise ValueError("FVX source checksum mismatch")
    with zipfile.ZipFile(source) as archive:
        archive.extractall(work)
    root = work / f"universal-pokemon-randomizer-fvx-{REVISION}"
    dswt = root / "dswt"
    shutil.copytree(CUSTOMIZATIONS / "dswt", dswt, ignore=shutil.ignore_patterns("__pycache__"))
    subprocess.run(["git", "apply", "--no-index", "--whitespace=nowarn", str(CUSTOMIZATIONS / "patches/dswt-fvx.patch")],
                   cwd=root, check=True, env={**os.environ, "GIT_CEILING_DIRECTORIES": str(work.resolve())})
    jar = work / "dswt-fvx.jar"
    subprocess.run([sys.executable, str(dswt / "build.py"), str(jar)], check=True)
    contents = BytesIO()
    with zipfile.ZipFile(contents, "w") as archive:
        for folder in ("dswt", "random/src/main", "romio/src/main", "utils/src/main"):
            for path in sorted((root / folder).rglob("*")):
                if (path.is_file() and "__pycache__" not in path.parts and path.suffix.lower() != ".dll"
                        and path.name != "pokeImageFRLG_9f.png" and not any(p.startswith("custom_player_graphics") for p in path.parts)):
                    archive.writestr(zipfile.ZipInfo("dswt-fvx/" + path.relative_to(root).as_posix()),
                                     path.read_bytes(), zipfile.ZIP_DEFLATED)
        archive.writestr(zipfile.ZipInfo("dswt-fvx/LICENSE.txt"), (root / "LICENSE.txt").read_bytes())
    return jar, {"source/dswt-fvx.zip": contents.getvalue(), "licenses/dswt-fvx.txt": (root / "LICENSE.txt").read_bytes()}
