# GTA 6 Cheat Menu

An in-game cheat menu for GTA 6 running in [VIctory](https://github.com/trustno1-coder/VIctory-NVIDIA).
It is a mod for [gta6-mod-sdk](https://github.com/KillianG/gta6-mod-sdk), which loads native DLL
mods into the game and draws their overlay.

> Supported title build: `6AF783D4` (Xbox Series `v1.0.2.1`). The menu checks the build and
> disables what it doesn't recognize.

## Features

| Feature | Status |
|---|---|
| God mode (player) | ✅ Blocks the ped damage event for the local player: bullets, falls, explosions, vehicles. The row shows `blocked/seen` hit counters |
| Unlimited ammo (player) | ✅ Your own weapons stop counting down, clip and reserve. Other peds are not affected, so police still run through their ammunition and reload. The row shows `held/seen` counters |
| Jam their guns | ✅ Everyone else's gun runs dry after its next shot, and reloading puts nothing in. Your own weapons are not affected. It applies to every gun in the game, with no range, and only while it is on. The row shows how many ammo writes it emptied |
| Wanted | 🚧 One row with three settings, see [below](#the-wanted-row). It works with known gaps |
| Raise wanted level | ⛔ Hidden for now: it raises you to 1 to 5 stars and the police respond, but it files a crime of its own into the game's records, which is not understood well enough yet. The code is still there, behind `raise_wanted_enabled` in `src/mod.cpp` |
| Teleport to waypoint | ✅ Works across the whole map; the title streams the destination in |
| Add money | ✅ Cash goes up at once; the HUD shows it on the next purchase |
| Set time of day | ✅ |
| Give weapon | ✅ Every weapon the game defines with a real model (115 on this build: pistols, rifles, shotguns, SMGs, melee, throwables), listed by its in-game name in the game's language and given at once with 500 rounds. See below for the carry limit |
| Spawn vehicle | ⛔ Hidden for now: the vehicle is created but never inserted into the world, and the game crashes a little later. The code is still there, behind `vehicle_spawn_enabled` in `src/mod.cpp` |
| God mode (vehicle) | 🚧 Research in progress |

In game, press **F5** to open the menu. Arrow keys move and change values (**Shift** for x100,
x10 on the weapon list), **Enter** runs the selected row. A line under the rows describes the
selected one.

### The Wanted row

Left/Right step through three settings; Enter steps forward and wraps. Only one is active at a
time.

| Setting | What it does |
|---|---|
| Normal | The game as it is |
| Hide Clothes and Face | Police who see you still give you stars, and the count can climb. They can report your gun over the radio. They never learn your face or clothes |
| Never wanted | Your crimes are not filed, so nothing is reported and nobody comes. A chase that is already running is ended |

Hide Clothes and Face cannot make the police forget what they already know. While they are after
you, or you stand in a heat zone that recognizes you, it is skipped and the step goes on to Never
wanted. The Normal setting shows `police on you` when this applies.

Known gaps:

- **Never wanted:** an officer who is watching you commit a crime still gives one blinking star,
  until that officer is out of action.
- **Never wanted:** a heat zone you already have is not removed. Ending a chase leaves the game's
  usual heat zone behind.
- **Hide Clothes and Face:** the gun is not hidden. Two attempts to clear it failed; they are
  recorded in a comment in `src/mod.cpp`.
- **Both:** an officer who sees a drawn weapon still reacts to it. That is the officer's own
  perception, not the wanted system.

**Weapons and the carry limit.** You carry two weapons plus the one in hand. When those are
taken, a given weapon goes to your inventory without being equipped, and the menu says so. Drop
one and give the weapon again. The list is read from the game itself once you are in game (its
item database and presets), so it shows every weapon the game defines, named in the game's
language.

## Install (prebuilt)

You need VIctory **`v2026.11.29.01` or later**, the first version with a mods folder. Nothing
else: the DLLs link the C++ runtime statically.

1. Download the zip from the [latest release](https://github.com/KillianG/gta6-cheat-menu/releases/latest).
   It contains the SDK host and the menu.
2. Copy its contents into `%LOCALAPPDATA%\victory\mods`:

   ```
   %LOCALAPPDATA%\victory\mods\
     gta6-mod-sdk.dll          the SDK host; VIctory loads it at every start
     gta6-mod-sdk\
       CheatMenuMod.dll        the menu; the host loads it
   ```

3. Turn frame generation off in VIctory, otherwise the menu may not show (see
   [limitations](#known-limitations)).

The log is `%LOCALAPPDATA%\victory\mods\gta6-mod-sdk\gta6-mod-sdk.log`. Attach it when you
report a problem.

To uninstall, delete `gta6-mod-sdk.dll` and the `gta6-mod-sdk` folder from
`%LOCALAPPDATA%\victory\mods`.

## Build from source

Requirements: Windows x64, Visual Studio 2022 (C++ workload), CMake 3.24+, Git.

1. Install the SDK host, either from the release zip (`gta6-mod-sdk.dll` only) or by building
   [gta6-mod-sdk](https://github.com/KillianG/gta6-mod-sdk#quick-start).
2. Clone this repo and build it. The build installs `CheatMenuMod.dll` into the mods folder:

   ```powershell
   git clone https://github.com/KillianG/gta6-cheat-menu.git
   powershell -ExecutionPolicy Bypass -File .\gta6-cheat-menu\build.ps1
   ```

   CMake fetches the SDK header at a pinned commit. To build against a local SDK checkout, add
   `-DFETCHCONTENT_SOURCE_DIR_GTA6_MOD_SDK=<path>` when you configure. To build without
   installing, add `-DGTA6_MOD_SDK_DEPLOY=OFF`.

To hot reload the menu, rebuild it while it is loaded and press **F9** in game. The menu then
shows "Hot reload complete" with its version for a few seconds, or "nothing new to load" when
the DLL on disk has not changed.

## How it works

Every address the menu uses is signature-checked and fails closed. The bindings (local player,
waypoint, wallet, world clock, ped damage pipeline) are written up in the SDK's
[`docs/build-6AF783D4.md`](https://github.com/KillianG/gta6-mod-sdk/blob/main/docs/build-6AF783D4.md).

**Weapons** go through the game's own NPC loadout code, with no write to the inventory:
- The game gives NPCs weapons through loadouts (`0x1404DD290`). A loadout entry names an item
  preset, and that entry is turned into an inventory transaction.
- The menu hands the player a one-entry loadout of its own. A hook on the loadout lookup returns
  it for the menu's id only.
- The player's inventory is normally refused by the loadout gate (`0x1404DD0A0`). The gate is
  forced open for the duration of the menu's own call only.
- The give runs on the game's update thread. The rounds come from the entry's ammunition count.

**Unlimited ammo** hooks the two routines that set a weapon's clip (`0x140DFA360`) and reserve
(`0x140DFB290`). A write that would lower the count is turned into the present value, for the
player's weapons only. A weapon is the player's when its ammo store (`weapon+0x348`) belongs to
the player's ped: the store is a part of a larger object whose owner sits just before it
(`[store - 8]`). Weapons with no store are left alone.

**Jam their guns** uses the same two hooks the other way round: a write for a weapon that is not
the player's becomes 0. It waits until the player's ped is known, so the player's own weapon is
never taken for somebody else's. A gun is only emptied when its count next changes, so everyone
gets one last round.

**The wanted settings** work on the player's crime state (`0x144F68B80` maps a ped handle to
it):
- A wanted score (`+0x5F28`) is turned into a level (`+0x5F2C`) by `0x1409B1440`. The level most
  of the game reads, at `+0xCC84`, is a copy refreshed every frame by `0x143BB4E00`; writing the
  copy does nothing lasting.
- Never wanted drops the player's crimes at two points: where a crime is created
  (`0x1430170D0`, the crime names its culprit through its virtual call at `+0x2F0`) and where a
  crime is filed against a crime state (`0x142DC30C0`). Crimes against the police only pass the
  second.
- A running chase is an object of its own (pool at `image+0x0A02CEB8`, suspect at `+0x2A78`).
  Never wanted ends the player's chases with the game's own routine (`0x142F483A0`), then resets
  the crime state with the game's reset (`0x142DC1550`).
- An officer having the player in sight raises a separate status (`+0x5F84`, `0x140E4F470`),
  which Never wanted blocks and clears (`0x1409B1BA0`).
- Hide Clothes and Face empties the score before it becomes a level and resets the crime state
  whenever something lands on it. It does not drop crimes or end chases.

**Raise wanted level** repeats what the game's own routine for forcing a minimum wanted score
does (`0x142DB6770`):
- It asks the game for the score at which the chosen level starts (`0x1409B1520`). Level 6
  exists in the code, but the score is capped just under it, so the row stops at 5.
- With no such crime on record yet, it files one of the kind `0xAF074F6D` against the player
  (`0x141DD72B0`), with no victim and no witness. Writing the score alone announces the level
  but draws no stars, because the HUD has no crime or chase to show.
- It adds the missing score to that crime's record and to a running chase, then writes the score
  (`0x141ABE650`) and lets the game turn it into a level.
- The stars start as unconfirmed and turn solid once an officer sees you, as with any crime.
- The whole routine it copies is hash-checked at load; the row is locked when it does not match.

Lowering is left out on purpose: taking the score away under a running chase left the stars in
a state of their own. Use Never wanted to lose the police.

## Known limitations

- **Frame generation:** its proxy swap chain hides the back buffer the overlay draws into, so
  turn it off. The menu still runs with frame generation on, but you may not see it. DLSS upscaling works either
  way.
- Only one title build is recognized (see above).

## License

[MIT](LICENSE).
