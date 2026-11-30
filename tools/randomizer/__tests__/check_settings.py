"""Compare a seeded export against UPR ZX using local cartridge dumps and a saved .rnqs preset."""
import argparse
from contextlib import ExitStack
import mmap
import os
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[2] / "scripts/port"))
from retail_port.nds import file_ids, file_span, narc_split


def compare_archives(reference, reference_output, dswt, dswt_output):
    """Check every named NitroFS file, descending into NARCs that DSWT also modified."""
    changed = 0
    overlaps = []
    differences = []
    with ExitStack() as stack:
        images = []
        for path in (reference, reference_output, dswt, dswt_output):
            reader = stack.enter_context(Path(path).open("rb"))
            images.append(stack.enter_context(mmap.mmap(reader.fileno(), 0, access=mmap.ACCESS_READ)))
        tables = [file_ids(image) for image in images]
        if tables[0].keys() != tables[1].keys() or tables[2].keys() != tables[3].keys():
            raise AssertionError("The export changed the list of game files")

        def compare(name, before, after, patched, actual):
            nonlocal changed
            if before == after and patched == actual:
                return
            if before == patched:
                if after != actual:
                    differences.append(name)
                else:
                    changed += 1
            elif all(data.startswith(b"NARC") for data in (before, after, patched, actual)):
                members = [narc_split(data)[0] for data in (before, after, patched, actual)]
                if len(members[0]) != len(members[1]) or len(members[2]) != len(members[3]):
                    differences.append(name + " member count")
                    return
                for i in range(len(members[2])):
                    if i < len(members[0]):
                        compare(f"{name}[{i}]", *(items[i] for items in members))
                    elif members[2][i] != members[3][i]:
                        differences.append(f"{name}[{i}] DSWT-only member")
            elif before == after or actual == after:
                # An unchanged reference member must stay intact, including DSWT's content.
                differences.append(name)
            else:
                overlaps.append(name)

        for name in tables[2]:
            parts = [image[slice(*file_span(image, table[name]))] if name in table else None
                     for image, table in zip(images, tables)]
            if parts[0] is None:
                if parts[2] != parts[3]:
                    differences.append(name + " DSWT-only file")
            else:
                compare(name, *parts)
    return changed, overlaps, differences


def replay(classes, jar, source, target, settings, seed):
    # UPR iterates a HashMap keyed by Type enums when picking weakness berries. Give both
    # HotSpot processes the same identity hash behavior for a byte-for-byte seeded comparison.
    result = subprocess.run(["java", "-XX:+UnlockExperimentalVMOptions", "-XX:hashCode=2", "-Xmx850m", "-Djava.awt.headless=true", f"-Djava.io.tmpdir={classes}",
                    "-cp", os.pathsep.join((str(classes), str(jar))), "ReplaySettings",
                    str(source), str(target), str(settings), str(seed)], cwd=classes, check=True,
                   capture_output=True, text=True)
    return next(line for line in result.stdout.splitlines() if line.startswith("Check value "))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("upstream-jar", "dswt-jar", "reference", "patched", "settings"):
        parser.add_argument("--" + arg, type=lambda value: Path(value).resolve(strict=True), required=True)
    parser.add_argument("--seed", type=int, default=16180339)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temporary:
        work = Path(temporary)
        subprocess.run(["javac", "--release", "11", "-cp", str(args.upstream_jar), "-d", str(work),
                        str(HERE / "ReplaySettings.java")], check=True)
        reference_out, dswt_out = work / "reference.nds", work / "dswt.nds"
        # Upstream keeps its extracted files beside its jar. Isolate concurrent test runs.
        upstream = work / "upstream.jar"
        shutil.copyfile(args.upstream_jar, upstream)
        reference_check = replay(work, upstream, args.reference, reference_out, args.settings, args.seed)
        actual_check = replay(work, args.dswt_jar, args.patched, dswt_out, args.settings, args.seed)
        if actual_check != reference_check:
            raise AssertionError(f"{actual_check} differs from reference {reference_check}")
        changed, overlaps, differences = compare_archives(args.reference, reference_out, args.patched, dswt_out)
        print(f"{changed} matching changes, {len(overlaps)} shared edits, {len(differences)} mismatches")
        for name in overlaps:
            print("Review shared edit", name)
        if differences:
            raise AssertionError("Game data differs: " + ", ".join(differences))
        if overlaps:
            raise SystemExit("Both DSWT and UPR edited these members. Verify the game-specific result.")


if __name__ == "__main__":
    main()
