"""Apply the pinned headless UPGR build after the verified Wonder Trade patch."""
from pathlib import Path
import secrets
import shutil
import subprocess
import tempfile
import zipfile

import bps
import bundle

OPTIONS = {"Starters": "starters", "Trainers": "trainers", "Wild encounters": "wild",
           "Static encounters": "static", "Trade evolutions": "evolutions"}


def supported(jar, entry):
    if not jar.is_file():
        return False
    try:
        with zipfile.ZipFile(jar) as archive:
            revisions = archive.read("cartridges.txt").decode("ascii").splitlines()
    except (OSError, ValueError, KeyError, zipfile.BadZipFile):
        return False
    return f"{entry['game_code']} {entry['revision']}" in revisions


def save(bundle_dir, source, output, options, jar):
    if not options:
        return bundle.patch_file(bundle_dir, source, output, numbered=True)
    if not set(options) <= set(OPTIONS.values()):
        raise ValueError("Unknown randomizer setting.")
    java = shutil.which("java")
    if not java:
        raise ValueError("Install Java 11 or later to randomize.")
    with tempfile.TemporaryDirectory(prefix="dswt-randomize-") as temporary:
        work = Path(temporary)
        entry, patched = bundle.patch_file(bundle_dir, source, work / "patched.nds")
        if not supported(jar, entry):
            raise ValueError("Randomization is unavailable for this revision.")
        randomized = work / "randomized.nds"
        command = [java, "-Djava.awt.headless=true", "-Xmx850m", f"-Djava.io.tmpdir={work}",
                   "-jar", str(jar.resolve()), str(patched), str(randomized),
                   str(secrets.randbits(63)), *sorted(options)]
        result = subprocess.run(command, cwd=work, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        if result.returncode:
            if b"UnsupportedClassVersionError" in result.stderr:
                raise ValueError("Install Java 11 or later to randomize.")
            raise ValueError("Randomization failed. Try fewer settings or save a patch-only ROM.")
        data = bundle.read_file(randomized, bps.MAX_FILE, "Randomized ROM")
        info = bundle.cartridge(data)
        if not info or (info["game_code"], info["revision"]) != (entry["game_code"], entry["revision"]):
            raise ValueError("Randomizer produced an unexpected cartridge.")
        output = bundle.write_new(output, data, numbered=True)
    return entry, Path(output)
