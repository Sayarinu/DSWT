"""Run the bundled DS randomizer after the verified Wonder Trade patch."""
from pathlib import Path
import shutil
import zipfile

import bundle

def supported(jar, entry):
    if not jar.is_file():
        return False
    try:
        with zipfile.ZipFile(jar) as archive:
            revisions = archive.read("cartridges.txt").decode("ascii").splitlines()
    except (OSError, ValueError, KeyError, zipfile.BadZipFile):
        return False
    return f"{entry['game_code']} {entry['revision']} {entry['output']['sha256']}" in revisions


def open_editor(bundle_dir, source, jar):
    from editor_session import EditorSession
    java = shutil.which("java")
    if not java:
        raise ValueError("Install Java 21 or later to open the randomizer.")
    entry, data = bundle.prepare_rom(bundle_dir, source, allow_patched=True)
    if not supported(jar, entry):
        raise ValueError("This revision has no verified randomizer profile.")
    return EditorSession(java, jar, entry, data)
