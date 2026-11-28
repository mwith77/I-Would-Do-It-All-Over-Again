# I Would Do It All Over Again

Starts a new game from any encounter or cinematic of The Last of Us Part I and
The Last of Us Part II, as Chapter Select starts one from a chapter, and offers
every chapter, encounter and cinematic on the select pages without the game
having been completed. In The Last of Us Part II it adds New Game+ Classic, a
New Game+ in which the upgrades carry over, the weapons unlock as the story goes
on, and each recipe unlocks when the player finds the item that grants it.

It also lets New Game+ start from a completed save the game does not hold,
keeps a copy of the game's checkpoint at each point the select pages start
from, and keeps up to 50 saves of each story.

Version 1.0.0, for The Last of Us Part I 1.1.5.0 (`tlou-i.exe`) and The Last
of Us Part II 1.6.10721.105 (`tlou-ii.exe`), both from Steam, with the version
numbers each game's Options menu shows. In any other version of the games it
offers neither saves 21 to 50 nor the kept checkpoints, nor, in Part II, New
Game+ Classic, and says so in its log; New Game+ from the last completed save
and the select starts' New Game+ Mode row, which work only with saves 21 to 50,
are then not offered either. Each of its other parts works only where it finds
the game's code as it expects, and its log names any part it leaves out.

It loads through
[Endure and Survive: Universal Mod Loader](https://github.com/mwith77/Endure-and-Survive)
(called TLOU Plugin Loader up to version 1.1.0), version 2.0.0 or later, and
does nothing without it. It also requires
[Mod Menu Framework](https://github.com/mwith77/Mod-Menu-Framework), version
1.3.0 or later, which draws its settings page and its boxes.

The release ZIPs, one for each game, are on this repository's Releases page and
on Nexus Mods:
[The Last of Us Part I](https://www.nexusmods.com/thelastofuspart1/mods/284),
[The Last of Us Part II](https://www.nexusmods.com/thelastofuspart2/mods/971).
The loader is on Nexus Mods for
[The Last of Us Part I](https://www.nexusmods.com/thelastofuspart1/mods/226)
and [The Last of Us Part II](https://www.nexusmods.com/thelastofuspart2/mods/868),
and the framework for
[The Last of Us Part I](https://www.nexusmods.com/thelastofuspart1/mods/227)
and [The Last of Us Part II](https://www.nexusmods.com/thelastofuspart2/mods/869).

## Chapter, Encounter and Cinematic Select

CHAPTER SELECT, ENCOUNTER SELECT and CINEMATIC SELECT offer every entry from
the start, in every story that has them: Part I's main story and Left Behind,
and Part II's main story and chronological story.

ENCOUNTER SELECT and CINEMATIC SELECT start a new game from the entry chosen,
as CHAPTER SELECT does from a chapter: the story goes on past the entry, and
the start is saved as the current autosave. Outside New Game+, and where no
checkpoint is kept for the start (below), an encounter starts with the
weapons, items, weapon upgrades and skills the game's own Encounter Select
gives it. A cinematic starts with those of the encounter before it in the
story that is played by the same character with the same inventory; where
there is none, it starts with its own weapons and items, with no weapon
upgrades or skills, as the game's own Cinematic Select gives them. Encounter
Select New Game and Cinematic Select New Game turn this off, each for its own
page (see Settings).

Every Chapter, Encounter and Cinematic Select start has a New Game+ Mode row,
with OFF, CLASSIC and FULL LOADOUT, whatever save is held. Left Behind, to
which the game gives no New Game+, has no such row.

- OFF starts a game that is not New Game+. Started while a New Game+
  playthrough is held, it leaves out that playthrough's chapter records,
  skills, weapon upgrades and the collectibles it found.
- CLASSIC and FULL LOADOUT start New Game+ from the completed save. Where the
  game does not hold that save, a NEW GAME+ box at START offers it (with New
  Game+ From Any Save ON, the save loaded last): YES loads it and makes the
  start from it, SELECT SAVE lists the saves to choose from where there is
  more than one, and NO starts nothing and leaves the START page as it was.
- A CLASSIC start keeps the weapons and items the start itself gives, and
  takes the completed game's weapon upgrades, skills, parts, supplements and
  training manuals, in Part I also its tool levels. A FULL LOADOUT start takes
  the completed game's weapons and items as well.

In Part I, CLASSIC and FULL LOADOUT are the game's own New Game+ modes. In
Part II, CLASSIC is New Game+ Classic (below), and FULL LOADOUT is the game's
own New Game+.

## Checkpoints kept at the select start points

In play, when the game makes its checkpoint at a point that Chapter, Encounter
or Cinematic Select starts from, the mod keeps a copy of it in its folder: the
player's inventory, weapon upgrades and skills, the collectibles and the
journal, and the state of the level and its tasks. One copy is kept for each
such point in each story, New Game+ mode (none, Classic or Full Loadout) and
difficulty; a Custom difficulty counts as the lowest of its five parts. The
newest copy replaces the one kept before, and all saves share them. Nothing is
kept while the game's own Encounter Select or Cinematic Select is played.

A Chapter Select start, and an encounter or cinematic start of the mod's, then
starts from the copy kept at its start point for the difficulty chosen, or
else from the one kept at the nearest higher difficulty, in the same story and
New Game+ mode: the player has the inventory, weapon upgrades and skills the
copy holds. At a New Game+ start, what the mode carries over from the
completed save takes the place of the copy's. Copies made by another build of
the game are not used, and are replaced as play keeps new ones.

## New Game+ from the last completed save

The game offers NEW GAME+ only while it holds a completed save. The mod
remembers the completed save loaded last, or the automatic backup the game
makes when a game is completed, keeps a copy of it in its folder, and shows
NEW GAME+ while it knows a completed save of the story: Part I's main story,
and Part II's main story and chronological story. Choosing NEW GAME+ opens the
game's own New Game+ pages.

Where the game does not hold that save, START shows a box, NEW GAME+ (NEW
GAME+: CHRONOLOGICAL for Part II's chronological story), asking "New Game Plus
starts from <save>. Load it now?", with the save named as the game names it.
YES loads the save and starts the new game with the difficulty and the other
choices made on the pages. Where more than one completed save of the story is
on the save list, SELECT SAVE lists them to choose from. NO leaves the page
with START.

Before such a load the autosave is kept: where the game backs it up, it does
so; otherwise the mod copies it into a free save, and where no save is free it
asks first, with the game's OVERWRITE AUTOSAVE question.

Where the remembered save has been deleted, the newest completed save of the
story on the save list is offered. Once every completed save of the story has
been deleted, YES first writes the mod's copy into a free numbered save, so
nothing is overwritten, and the box names it by that save's number.

With New Game+ From Any Save ON, NEW GAME+ can start from any save of the
story: the box offers the save loaded last, and SELECT SAVE lists every save of
the story. Started from a save that is not complete, the new game carries over
that save's present weapons, upgrades, skills, parts and supplements.

## New Game+ Classic (Part II)

The New Game+ pages of The Last of Us Part II get a New Game+ Mode row, with
CLASSIC and FULL LOADOUT, and the game's descriptions of New Game+ name both.
FULL LOADOUT is the game's own New Game+. In a CLASSIC playthrough the upgrades
carry over from the previous playthrough, with the parts, supplements and
training manuals; weapons unlock as the story goes on, and each recipe unlocks
when the player finds the item that grants it. In the skill trees, an upgrade
that needs something found in play, such as a weapon or a recipe, stays locked
until it has been found, and so does every upgrade after it in its branch.

The save list and a save's card show a Classic save as New Game+ (Classic), and
a Classic save loaded later plays on as Classic.

## Saves 21 to 50

Each story keeps up to 50 numbered saves in place of the game's 20: Part I's
main story and Left Behind, and Part II's main story and chronological story.
Part II's No Return is left as the game has it. Saves 21 to 50 are numbered as
the game numbers its own and kept beside them in the game's save folder, in the
folders `SAVEFILE100` to `SAVEFILE129` for the main story and `SAVEFILE200` to
`SAVEFILE229` for Left Behind or the chronological story. Apart from the
mod's copies for New Game+ (above), the game's own code makes, loads and
deletes them. The save page lists every save, newest first.

A new save goes to the game's first free save of 1 to 20, or else to the first
free save of 21 to 50, and so does the automatic backup the game makes of the
autosave; a Permadeath or speedrun playthrough's backup goes over that
playthrough's own save, as the game chooses it.

## Files

| File | Contents |
| --- | --- |
| `i_would_do_it_all_over_again.cpp` | The mod: the select pages and their starts, the New Game+ Mode row, the kept checkpoints, New Game+ from the last completed save, Part II's New Game+ Classic, and saves 21 to 50. |
| `i_would_do_it_all_over_again.rc` | The version resource, and `i_would_do_it_all_over_again.ini` built into the DLL as its default settings. |
| `i_would_do_it_all_over_again.ini` | The settings, with their defaults, the same in both games. |
| `tlou_plugin_sdk.h` | The loader header the mod includes (Endure and Survive 2.0.0's). |
| `build_again.bat` | Builds the DLL. |
| `LICENSE` | The MIT License. |
| `The Last of Us - Part 1\Mods\Mod Menu Framework\Mod Menus\i_would_do_it_all_over_again.menupage`, `The Last of Us - Part 2\Mods\Mod Menu Framework\Mod Menus\i_would_do_it_all_over_again.menupage` | The settings page, one for each game. |

The folders `The Last of Us - Part 1` and `The Last of Us - Part 2` are laid
out as their files go into each game's folder.

## Building

From the x64 Native Tools Command Prompt for Visual Studio, which provides
`cl` and `rc`, run `build_again.bat` in this folder. It builds
`i_would_do_it_all_over_again.dll` and its map,
`i_would_do_it_all_over_again.map`. One DLL serves both games.

## Installing

Laid out as it goes into the game folder, under a folder of its own in `Mods`:

    Mods\I Would Do It All Over Again\      i_would_do_it_all_over_again.dll
    Mods\Mod Menu Framework\Mod Menus\      i_would_do_it_all_over_again.menupage (that game's page)

Each game's release ZIP holds these files under `Mods`, and is extracted into
that game's folder, the one holding `tlou-i.exe` or `tlou-ii.exe`. It needs
Endure and Survive: Universal Mod Loader 2.0.0 or later in the same game, which
loads it, and Mod Menu Framework 1.3.0 or later for its settings page and its
boxes.

The ZIPs carry no ini. Each time the game starts, the mod writes
`i_would_do_it_all_over_again.ini` beside its DLL where it is missing or empty,
and adds any setting it lacks, keeping every value already set, so updating
never resets it.

Beside its DLL the mod keeps:

| File | Contents |
| --- | --- |
| `i_would_do_it_all_over_again.ini` | The settings. |
| `i_would_do_it_all_over_again_new_game_plus.ini` | For each story with New Game+: the completed save remembered, the save loaded last, and the save the mod's copy was made from. |
| `MainStoryCompletedSave\`, `ChronologicalStoryCompletedSave\` | The mod's copy of the completed save of the main story and, in Part II, of the chronological story. |
| `i_would_do_it_all_over_again_checkpoints_<story>_<mode>_<difficulty>.bin` | The kept checkpoints, one file for each story, New Game+ mode and difficulty. |
| `i_would_do_it_all_over_again.log` | The log. |

Uninstalling is deleting `Mods\I Would Do It All Over Again`, which also
deletes the kept checkpoints and the mod's copies of completed saves, and
`Mods\Mod Menu Framework\Mod Menus\i_would_do_it_all_over_again.menupage`. No
file of the game's own is changed. Without the mod, the game lists only its
own 20 saves of each story: saves 21 to 50 stay in their folders, unlisted, and
are listed again once the mod is back. A New Game+ Classic save loads as the
game's own New Game+, with Full Loadout.

## Settings

The page, I WOULD DO IT ALL OVER AGAIN, the same in both games, has three
settings:

| Setting | In the ini | Default | What it does |
| --- | --- | --- | --- |
| New Game+ From Any Save | `newGamePlusFromAnySave` | OFF (`0`) | NEW GAME+ can start from any save of the story, not only a completed one: the box at START offers the save loaded last, and SELECT SAVE lists every save of the story. Off, NEW GAME+ starts only from a completed save. |
| Encounter Select New Game | `encounterSelectNewGame` | ON (`1`) | ENCOUNTER SELECT starts a new game from the encounter chosen, as CHAPTER SELECT does from a chapter: the story goes on past the encounter, and the start is saved as the current autosave. Off, ENCOUNTER SELECT runs as the game has it: the encounter is played on its own, nothing is saved, and quitting returns to the menu with the save held before. |
| Cinematic Select New Game | `cinematicSelectNewGame` | ON (`1`) | The same for CINEMATIC SELECT and the cinematic chosen. Off, the cinematic is played on its own, nothing is saved, and the game goes back to the menu with the save held before. |

With Encounter Select New Game or Cinematic Select New Game OFF, every entry of
that page is still offered, and its starts have no New Game+ Mode row. The
settings are kept in `i_would_do_it_all_over_again.ini`, and a change, from the
page or in the ini, takes effect while the game runs; the two select settings
are read at each choice of an encounter or cinematic. A setting the ini lacks
takes its default.

## Logs

The mod keeps one log,
`Mods\I Would Do It All Over Again\i_would_do_it_all_over_again.log`, newest
line first, at most 1 MB, and writes only failures and errors.
