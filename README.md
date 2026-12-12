<div align="center">

# DSWT

**Wonder Trade for the Gen IV/V Pokémon.**

Offer a Pokémon from your own Gen IV or Gen V game, keep playing, and collect whatever another player sent from a game in the same generation.

[![CI](https://github.com/Sayarinu/DSWT/actions/workflows/validate.yml/badge.svg?branch=main)](https://github.com/Sayarinu/DSWT/actions/workflows/validate.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue)](LICENSE)
![Platforms](https://img.shields.io/badge/patcher-Windows%20%7C%20macOS%20%7C%20Linux-lightgrey)

[**Download**](#download) · [Features](#features) · [Guide](https://github.com/Sayarinu/DSWT/wiki) · [FAQ](#faq)

</div>

---

## Features

- **Wonder Trade.** Offer a Pokémon from the game's own menu, keep playing, and collect a random Pokémon another player sent. Gen IV games trade with Gen IV games, and Gen V with Gen V.
- **GTS.** The game's own Global Trade Station works again: deposit a Pokémon and ask for one in return, or search what other players offer.
- **Trade with friends.** Patched games trade directly with friends through the game's own Wi-Fi menus, using friend codes. On a DSi or 3DS, the DS Companion pairs two players with a short trade code.
- **Custom Pokémon, if you want them.** Turn on **Allow custom** to Wonder Trade randomized Pokémon with other players who allow them too.
- **Safe trades.** Every Pokémon that goes through the server is checked with [PKHeX.Core](https://github.com/kwsch/PKHeX), and every step is saved, so a crash or lost connection never loses or duplicates a Pokémon.

## Download

DSWT is a patch. **We do not provide any Nintendo files:** you need your own copy of the game.

| | Patched game | DS Companion |
|---|---|---|
| **Plays on** | melonDS 1.1 on Windows, macOS or Linux | A DSi or 3DS with TWiLight Menu++, in DSi mode |
| **Uses** | A patched copy of your ROM | Your unmodified game: a save on the SD card, or the cartridge |
| **Wonder Trade** | Yes | Yes |
| **GTS** | Yes | No |
| **Trade with friends** | In the game's Wi-Fi menus, with friend codes | With a trade code |
| **Download** | **DSWT Patcher** from the [Releases page](https://github.com/Sayarinu/DSWT/releases/latest) | `dswt.nds` from the [Releases page](https://github.com/Sayarinu/DSWT/releases/latest) |
| **Setup** | [Install](https://github.com/Sayarinu/DSWT/wiki/Install) | [DS Companion](https://github.com/Sayarinu/DSWT/wiki/DS-Companion) |

For the patched game, open DSWT Patcher, choose your ROM and save the patched copy. Supported games and languages are listed on **[Language Support](https://github.com/Sayarinu/DSWT/wiki/Language-Support)**.

## FAQ

**Do you provide the game?**
No. DSWT ships no ROMs, BIOS files, saves or game assets. You patch a copy of a game you own.

**Is my save uploaded?**
No. The server keeps a random ID for your save, a protected credential, the Pokémon you trade with their trainer details, and your trade history, to prove ownership and recover trades.

**What if the server is down, or the game crashes mid-trade?**
Your Pokémon stays safe. The game finishes what it can when it starts, and the rest finishes the next time you open Wonder Trade. See [Troubleshooting](https://github.com/Sayarinu/DSWT/wiki/Troubleshooting).

**Can I use save states or restore an old save?**
Please don't. The server tracks each save's progress, so an older copy can lose its pending trade.

**Does it work on a real DS?**
On a DSi or 3DS, yes: the **[DS Companion](https://github.com/Sayarinu/DSWT/wiki/DS-Companion)** trades from your Gen IV or Gen V save or cartridge over normal Wi-Fi. The patched game is made for melonDS 1.1.

**Can I see how it works?**
Yes. All of the code, including the server, is in this repository. [Project Outline](https://github.com/Sayarinu/DSWT/wiki/Project-Outline) explains how the parts fit together.

## Contributing

Bug reports and pull requests are welcome. Please open an [issue](https://github.com/Sayarinu/DSWT/issues) first, then read [AGENTS.md](AGENTS.md) for the layout, checks and branch, commit and pull request rules. Developer guides are in the [wiki](https://github.com/Sayarinu/DSWT/wiki).

## Credits

DSWT is built on the work of these open source and community projects. Thank you to everyone behind them.

- **Games:** the decompilations by [pret](https://github.com/pret) ([Diamond/Pearl](https://github.com/pret/pokediamond), [Platinum](https://github.com/pret/pokeplatinum), [HeartGold/SoulSilver](https://github.com/pret/pokeheartgold)), [aletheia](https://github.com/Project-Holon/aletheia) (Black/White) and [pokebw2](https://github.com/fuddlesworth/pokebw2) (Black 2/White 2).
- **DS Companion:** [BlocksDS](https://github.com/blocksds/sdk), [libnds](https://github.com/blocksds/libnds), [DSWiFi](https://github.com/blocksds/dswifi), [FeOS Sound System](https://github.com/fincs/FSS) and the [Galmuri](https://github.com/quiple/galmuri) font.
- **Trading:** [PKHeX](https://github.com/kwsch/PKHeX), [Mbed TLS](https://github.com/Mbed-TLS/mbedtls), [gRPC](https://github.com/grpc/grpc), [Boost](https://www.boost.org/) and [PostgreSQL](https://www.postgresql.org/).
- **DSWT Patcher:** [Flips](https://github.com/Alcaro/Flips) and [Universal Pokémon Randomizer FVX](https://github.com/upr-fvx/universal-pokemon-randomizer-fvx).
- **Playing:** [melonDS](https://github.com/melonDS-emu/melonDS) and [TWiLight Menu++](https://github.com/DS-Homebrew/TWiLightMenu).

The wiki's [Credits](https://github.com/Sayarinu/DSWT/wiki/Credits) page has the full list and what each project is used for.

## License

Original DSWT work is under the [MIT License](LICENSE). The legality validator in [`src/validator/`](src/validator/) is GPL-3.0-or-later and carries its own notices. These licenses do not cover the games, their assets or other third-party components. See [NOTICE](NOTICE) and the [license texts](LICENSES/) and [component notices](LICENSES/notices/).

## Disclaimer

DSWT is an independent, unofficial fan project. It is not affiliated with, endorsed by or sponsored by Nintendo, Game Freak, Creatures or The Pokémon Company. Pokémon and Nintendo DS are trademarks of their respective owners.
