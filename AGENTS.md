# Contributor guide

This guide is for people and coding agents working on DSWT. Read it before
changing code. [`README.md`](README.md) covers what the project does for players,
and the [wiki](https://github.com/Sayarinu/DSWT/wiki) explains how to build and run it.

## Project

DSWT adds online trading to the Gen IV and Gen V Pokémon games. It has three parts:

- **Patched games:** DSWT's client code added to each game.
- **DS Companion:** a DSi homebrew app that trades from an unmodified game's save.
- **Server:** a C++ trade service with a separate .NET legality validator.

The games are not in this repository. Builds combine the code in `src/client/`
with pinned upstream sources and your own cartridge dump in the gitignored
`game/` directory, which a fresh clone does not have. The checks below do not
need a dump. To build a game, follow
[Build from Source](https://github.com/Sayarinu/DSWT/wiki/Build-from-Source).

## Layout

| Path | Contents |
| --- | --- |
| `src/client/core/` | Shared DS client code, save layouts and native tests |
| `src/client/games/` | Game adapters, integration patches, resources and upstream pins |
| `src/client/companion/` | DS Companion, built on the client core with BlocksDS |
| `src/server/` | C++ server: HTTPS gateway for the DS, gRPC backend, matcher, ledger, Wi-Fi and GTS services |
| `src/validator/` | Legality service in .NET, built on PKHeX.Core |
| `src/shared/protocol/` | Wonder Trade wire contract shared by the DS and server |
| `deploy/` | Docker Compose, Terraform and monitoring |
| `scripts/` | Build, prepare and port entry points, with tests beside each group |
| `tools/` | Self-contained programs and builder images: patcher app, randomizer, local stack, release tooling |
| `LICENSES/` | License texts, component notices and redistribution decisions |

## Rules

- Never commit anything under `game/`, or any ROM, BIOS, firmware, save, key or
  `.env` file.
- The DS cannot use gRPC. Keep the game's wire protocol within Nintendo DS
  networking limits, and use gRPC only between server-side services.
- A change to `src/shared/protocol/` affects both the DS client and the server.
  Update and test both sides.
- Do not add services, infrastructure or protocols without a project need.
- `src/validator/` is GPL. Keep its source and notice obligations intact, and
  preserve upstream notices everywhere else.
- When updating an upstream game source, record the new revision in
  `src/client/games/UPSTREAM.md` and the matching `src/client/games/upstream*.json`.
- Keep one-off and test-only scripts in the gitignored `testing-scripts/` folder.

## Checks

CI runs these on every pull request. Run the sections your change touches before
opening one, and say in the pull request if you could not run one. Commands run
from the repository root and need Python 3.12 or newer, Docker, and CMake with a
C compiler for the native tests.

```sh
# Lint Python (needs ruff)
ruff check scripts tools deploy src/validator

# Test build and port tools, client contracts, deployment and validator tooling
for suite in scripts/build/tests scripts/prepare/tests scripts/port/tests src/client/core/tests/contracts src/client/games/tests deploy/__tests__ src/validator/__tests__; do
  python3 -m unittest discover -s "$suite"
done

# Test local stack, CI policy and image audit
python3 -m venv game/policy-venv
game/policy-venv/bin/pip install --require-hashes -r tools/local-stack/requirements.txt
game/policy-venv/bin/python tools/local-stack/isolation.py policy
game/policy-venv/bin/python -m unittest discover -s tools/local-stack/__tests__
python3 -m unittest discover -s tools/image-audit/__tests__

# Test patcher, randomizer and release tools
python3 tools/bps-patch/patcher.py prepare
DSWT_FLIPS_PROVENANCE="$(ls "$PWD"/game/tools/flips-v198-*/provenance.json)" \
  python3 -m unittest discover -s tools/bps-patch/__tests__
python3 -m unittest discover -s tools/patcher-app/__tests__
python3 -m unittest discover -s tools/randomizer/__tests__

# Build and test connectivity server
docker build --platform linux/amd64 -f src/server/Dockerfile -t dswt-server .

# Test client core and TLS transport
tls_source="$(python3 scripts/prepare/prepare-tls.py)"
cmake -S src/client/core/tests -B game/tls-tests -DMBEDTLS_SOURCE="$tls_source"
cmake --build game/tls-tests --parallel 2
ctest --test-dir game/tls-tests --output-on-failure
python3 src/client/core/tests/test_tls.py game/tls-tests/tls_probe

# Build and test DS companion
cmake -S src/client/companion/tests -B game/companion-tests
cmake --build game/companion-tests --parallel 2
ctest --test-dir game/companion-tests --output-on-failure
scripts/build/build-companion.sh
docker run --rm --network none -v "$PWD/game/companion:/out:ro" dswt-companion-builder sh -c '"$BLOCKSDS/tools/ndstool/ndstool" -i /out/dswt.nds'
python3 scripts/build/package-companion.py --check

# Build and test isolated legality validator
docker build -f src/validator/Dockerfile --target validator-tests -t dswt-validator-tests .
docker run --rm --user 1654:1654 --memory 512m --cpus 2 --pids-limit 128 \
  --network none --read-only --tmpfs /tmp:rw,noexec,nosuid,nodev,size=64m \
  dswt-validator-tests
```

CI also scans the full history with gitleaks and runs `git diff --check` on the
pull request. The required check names are listed in
`.github/repository-settings.json`; renaming a job means updating that file.

## Workflow

- For anything beyond a small fix, open or find a
  [GitHub issue](https://github.com/Sayarinu/DSWT/issues) first.
- Branch from the latest `main` with a short descriptive name, such as
  `fix-trade-recovery`.
- Write commit subjects in the imperative, such as `Fix trade recovery`.
- Keep each pull request to one change, and fill in the template: the related
  issue if there is one, what changed and why, and any material risks.
- Stop once the pull request is open and its checks pass. Do not merge it, turn on
  auto-merge or ask someone else to merge it. A maintainer reviews it and decides
  when to merge, because server changes on `main` deploy to production
  automatically.

## Documentation

- Guides for players and developers live in the
  [wiki](https://github.com/Sayarinu/DSWT/wiki). If your change makes a page
  wrong, update it, or describe the needed edit in the pull request if you cannot.
- Keep `README.md` short and written for players. Avoid adding other docs to the
  repository unless something depends on them.
- Put debugging notes and root causes in the issue or pull request, not the wiki.
