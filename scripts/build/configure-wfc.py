#!/usr/bin/env python3
"""Finish a linked ROM with the configured WFC domain and plain HTTP NAS login.
The connection header selects the default. DSWT_WFC_RELEASE and DSWT_WFC_DOMAIN override it.
"""

import argparse
import re
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "port"))
from retail_port import wfc, wfc_profile


def bw2_symbols(path):
    row = re.compile(r"^\s+([0-9A-Fa-f]{8})\s+[0-9A-Fa-f]{8}\s+\.(?:rodata|data)\s+(\S+)\s")
    found = {}
    with path.open(encoding="latin-1") as lines:
        for line in lines:
            match = row.match(line)
            if match and match[2] in wfc.DIGEST_SYMBOLS:
                if match[2] in found:
                    raise ValueError(f"Ambiguous overlay digest symbol {match[2]}")
                found[match[2]] = int(match[1], 16)
    if found.keys() != set(wfc.DIGEST_SYMBOLS):
        raise ValueError("Missing overlay digest symbols in the Black 2/White 2 link map")
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--connection-header", type=Path, help="Wonder Trade header used to build the game")
    parser.add_argument("--map", type=Path, help="Black 2/White 2 ARM9 link map")
    args = parser.parse_args()
    try:
        profile = wfc_profile.configuration(connection_header=args.connection_header)
        if args.input.stat().st_size > wfc.MAX_ROM or args.input.resolve() == args.output.resolve():
            raise ValueError("Need a separate linked ROM within cartridge capacity")
        rom = wfc.configure(args.input.read_bytes(), profile, bw2_symbols(args.map) if args.map else None)
        with tempfile.TemporaryDirectory(dir=args.output.parent, prefix=".wfc-") as staging:
            product = Path(staging) / "configured.nds"
            product.write_bytes(rom)
            product.replace(args.output)
    except (ValueError, OSError) as error:
        parser.exit(1, f"Cannot configure Wi-Fi: {error}\n")


if __name__ == "__main__":
    main()
