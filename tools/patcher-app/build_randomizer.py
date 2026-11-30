"""Build the pinned headless UPGR fork and keep its exact source for distribution."""
import hashlib
import subprocess
import sys
import urllib.request
import zipfile

REVISION = "ff6655c9aceef9ce518cc865c5425e1a80e422fc"
SOURCE_SHA256 = "f9f8a627f47bf861852fe09e16349008e3109676643a390c49b5ebf66855acd9"
URL = f"https://codeload.github.com/Sayarinu/dswt-randomizer/zip/{REVISION}"


def build(work, source=None):
    if source is None:
        source = work / "randomizer-source.zip"
        urllib.request.urlretrieve(URL, source)
    if hashlib.sha256(source.read_bytes()).hexdigest() != SOURCE_SHA256:
        raise ValueError("Randomizer source checksum mismatch")
    with zipfile.ZipFile(source) as archive:
        archive.extractall(work)
    root = work / f"dswt-randomizer-{REVISION}"
    jar = work / "dswt-randomizer.jar"
    subprocess.run([sys.executable, str(root / "dswt/build.py"), str(jar)], check=True)
    return jar, {"source/dswt-randomizer.zip": source.read_bytes(),
                 "licenses/dswt-randomizer.txt": (root / "LICENSE.txt").read_bytes()}
