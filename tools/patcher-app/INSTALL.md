# Install Wonder Trade

DSWT adds Wonder Trade to your own copy of a Pokémon DS game. It changes your
game; no game files are included. The full guide is at
https://github.com/Sayarinu/DSWT/wiki.

## What you need

- A dump of your own cartridge. Trimmed dumps work.
  - English, US or European, and French, German, Italian or Spanish: Pokémon
    Platinum, Diamond or Pearl (Rev 5), HeartGold or SoulSilver.
  - Japanese: Pokémon Diamond, Pearl, Platinum, HeartGold or SoulSilver.
  - Korean: Pokémon Platinum, Diamond, Pearl, HeartGold or SoulSilver.
  - Pokémon Black, White, Black 2 or White 2, the English cartridge sold in the
    US and Europe.

  Other versions and languages are recognised but not supported yet.
- melonDS 1.1. Physical DS hardware isn't supported yet. Run a patched Black,
  White, Black 2 or White 2 in DS mode: in melonDS's **Config** > **Emu
  settings**, set **Console type** to **DS**. DSi mode doesn't work with the
  patched game.
- DSWT Patcher for your computer: the one file to download from the release page.
  It carries every patch. Other patching tools such as Flips don't work.

## Patch your game

1. Back up your save file.
2. Choose your cartridge dump or an unrandomized Wonder Trade ROM from the matching release.
3. For a randomized game, install Java 21 or later and choose **Randomizer**. The
   launcher opens the **Randomizer** tab for your verified Wonder Trade game. Choose a category,
   pick your settings, then select **Save Randomized ROM**. Use **Presets & Seeds** to share settings.
   Custom names and batch exports have their own pages. Switching to **Patcher** keeps your settings.
4. For a patch-only copy, choose **Save Patched ROM** in the patcher.
5. Check the saved filename. A used name gets a number, such as
   `Platinum (1).nds`. Give the save file the matching name before opening
   the game in melonDS.

The editor supports the 45 verified Wonder Trade ROMs from DSWT 0.7.0.
Settings use UPR FVX 1.6.3. Drag a slider or use its adjacent number control
where available. Choose **Misc. Tweaks** → **Forgettable HMs** to let Pokémon
forget HM moves when learning a new move. Options follow each game's mechanics. Black 2 and White 2, for example, have a
move tutor selection. Japanese Diamond and Pearl use trainer scripts that UPR's
Double Battle Mode cannot patch.

The apps aren't code-signed. On Windows choose **More info**, then **Run
anyway**. On macOS (Apple silicon) Control-click the app, choose **Open**, then
confirm. On Linux, mark `DSWT Patcher` as executable. `SHA256SUMS` on the release
page lists every file's checksum.

## Trade

Open the menu and choose **Wonder Trade**. In HeartGold and SoulSilver it's on the
touch-screen menu. In Black, White, Black 2 and White 2 it's on the second page of
the X menu: turn the page with Left or Right past the edge of the grid, with L or
R, or by tapping the page number. In Black 2 and White 2, if the menu has a free
slot, Wonder Trade takes it instead. Pressing Select while the menu is open also
opens it. In other languages the entry uses your game's name for it, such
as **ECHANGE MIRACLE**, **WUNDERTAUSCH** or **ミラクルこうかん**, and its screens
use your game's language. A brand-new save may ask
you to keep playing for a moment first, to gather randomness that secures your
connection.

1. Choose **Wonder Trade**, pick a party Pokémon and confirm. It leaves your
   party and waits on the server. You can offer one Pokémon at a time.
2. Keep playing, and come back whenever you like.
3. Choose **Collect result** to receive your Pokémon in your party, or your PC if
   your party is full. If nobody has matched yet, your Pokémon keeps waiting.
4. Before a match, **Cancel offer** gives your Pokémon back.

Every game trades with every other, and a Pokémon is only sent to a game that can
hold it. Trade evolutions happen when you collect. If your party and PC are full,
your result waits until you make space.

You can't offer an Egg, a Pokémon holding mail, one with a ball capsule, your last
Pokémon that can battle, or an exact copy of one you already have. For Pokémon with randomized encounters, enable
**Allow custom Pokémon** in Wonder Trade. Custom Pokémon can match only with
another player who enabled it. Standard offers use the usual legality checks.
Unsupported data and blocked names are still refused.

## If something goes wrong

Every step of a trade is saved, so an interrupted trade picks up where it left off.

- **Connection error:** choose Retry. Your Pokémon and your place are kept.
- **The game closed or crashed mid-trade:** start it normally. It finishes what it
  can by itself, and the rest finishes the next time you open Wonder Trade. You can
  play and save as usual meanwhile.
- **"Trade recovery required" at startup:** choose **Connect and retry**.
- **Error -52000 on melonDS:** quit melonDS completely and open it again.
- **Don't** restore an old save, load a savestate or copy a save to get around an
  error. An older copy can lose its pending trade.
- Let the game finish saving and close melonDS normally. A crash before your save
  reaches the disk can put it behind the server.

## Privacy

The server keeps a random ID for your save, a protected credential, the Pokémon
you trade with their trainer details, and your trade history, to prove ownership
and recover trades. Your save file is never uploaded.

## Notices

See `LICENSE`, `NOTICE` and the third-party notices in this bundle. Pokémon
belongs to its owners; this project is unofficial and includes no game data.
