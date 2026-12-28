Skullburglar
============

A native port of 50 Cent: Blood on the Sand (Xbox 360, 2009) for Windows, Linux, the Steam Deck and macOS
(Apple silicon).

You need your own copy of the game: a disc image (.iso) or an extracted copy of the disc. Nothing from the game
is included here.


Installing
----------

Windows  Run the -setup.exe. It installs to C:\Games\Skullburglar (you can pick another folder) with a Start
         menu entry, and needs no administrator rights. If SmartScreen says it "protected your PC", choose
         More info, then Run anyway. Uninstall from Settings > Apps.
         Or unpack the .zip anywhere you can write and run bots.exe: no installer, but it doesn't update itself.

macOS    Open the .dmg and drag Skullburglar into Applications. The app is not notarized, so the first time
         macOS refuses to open it: open System Settings > Privacy & Security, scroll down to the message about
         Skullburglar and choose Open Anyway (or run: xattr -dr com.apple.quarantine /Applications/Skullburglar.app).
         Needs macOS 13.3 or later on an Apple silicon Mac.

Linux    Either the .AppImage (make it executable and run it) or the .tar.xz (unpack it and run ./bots).
         Needs Vulkan graphics drivers.

Steam Deck  Copy the .AppImage to the Deck, make it executable (Properties > Permissions in the file manager) and
            add it to Steam with "Add a Non-Steam Game". It runs in Game Mode. The launcher works with the
            controls (see below); typing the disc image's path needs the on-screen keyboard (STEAM + X).


The launcher
------------

Every start opens the launcher. The first time it asks for your disc image or extracted disc and installs the
game files (a few minutes). After that it holds the settings: resolution, VSync, frame cap, fullscreen, intro
movies, renderer, mouse sensitivity and key bindings. Every change is saved as you make it (a brief "Saved" shows at
the bottom), so you can quit without pressing Play; Play starts the game.

To go straight in, press START on a controller (OPTIONS on a PlayStation pad) or Enter on the keyboard. The launcher
also works with a controller throughout: the d-pad or left stick moves, A (Cross) selects and B (Circle) goes back.

When a newer version is out, the launcher says so and its Download button opens the download page (turn
"Check for new versions" off to stop it looking).

To skip the launcher and go straight into the game, start it with --launcher=false (on the Deck: put that in the
Steam shortcut's Launch Options).

The first start also compiles the game's shaders for your GPU, with a progress screen (seconds to about half a
minute). Later starts reuse them.


Playing
-------

A controller works as on the Xbox. With a DualShock 4 or DualSense the prompts show PlayStation buttons; the
launcher's "Controller button prompts" setting can pick Xbox or PlayStation instead. Keyboard and mouse:

  Move          W A S D              Fire              Left mouse button
  Cover, run    Space                Reload, pick up   R
  Special move  E or F               Gangsta Fury      Q
  Grenade       G or middle button   Next grenade      T
  Taunt         C                    Weapons           1-4, arrows, mouse wheel
  Objectives    Tab                  Pause             Escape
  Aim           Right button, Shift  Fullscreen        F11

Menus work with the mouse. Button prompts follow the device you last used. Keys can be changed in the launcher.
To quit, choose Quit on the main menu or close the window.


Co-op
-----

The story can be played by two people, three ways. All of them are in the launcher's Co-op section.

LAN co-op (two computers on the same network; on by default)
  1. Player 1 starts a story (Play Game, then New Story or a chapter).
  2. Player 2 picks Play Game, then Join COOP, chooses a sidekick and weapons, then Find Game.
  3. Player 1's game shows up in the Game List; select it to join. X refreshes the list.
  Windows, Linux, the Steam Deck and macOS can play together. On Windows, the launcher asks Windows Firewall for
  network access the first time: choose Allow, or games won't be found. The line under "LAN co-op" in the launcher
  says whether the firewall allows it; if it's blocking, "Allow Skullburglar" fixes it (Windows asks for
  administrator permission).
  It uses UDP ports 24001 and 17777. If the list stays empty on a network that blocks broadcasts, start the game
  with --netplay_peers=<the other computer's IP address>. Turn LAN co-op off in the launcher if you don't want
  others on your network to see your story.

Split-screen co-op (one screen; experimental)
  Turn on "Split-screen co-op" in the launcher. During a story, press START on a second controller to join as
  player 2. Player 2 leaves with Quit in their pause menu.

Two windows on one PC (experimental)
  Turn on "Co-op on this PC, two windows". Player 2's window opens next to player 1's: player 1 starts a story,
  player 2 picks Play Game, then Join COOP. "Co-op controllers" picks which pad is whose.


Where things are kept
---------------------

Game files (installed by the launcher)
  Windows  %LOCALAPPDATA%\bots-recomp\game
  macOS    ~/Library/Application Support/bots-recomp/game
  Linux    ~/.local/share/bots-recomp/game
  To keep them somewhere else (another drive, or the install folder), click "Choose another folder..." in the
  launcher before installing. They go in a folder named game inside the folder you choose. If you already installed
  them, click "Reinstall from a disc image...", then "Choose another folder...", or move the game folder there
  yourself and choose the folder it's in. A game folder next to bots (bots.exe on Windows) is found on its own,
  without choosing it. The macOS app and the Linux AppImage are read-only, so choose a folder for those instead.

Saves, settings (bots.toml) and the shader cache
  Windows  Documents\bots
  macOS    ~/.local/share/bots
  Linux    ~/.local/share/bots

Logs
  Windows  logs\ in the install folder (and a crash-<number>.dmp if it crashes)
  macOS    ~/Library/Logs/Skullburglar
  Linux    logs/ next to bots; the AppImage writes ~/.local/state/bots-recomp/logs, one bots-<time>.log per
           launch (newest 10 kept)

Portable mode (keep everything in one folder)
  Create an empty file named portable.txt and the game keeps its saves, settings (bots.toml), shader cache and logs
  in a folder named bots-data next to it, instead of your user folders above. Delete the file and it goes back.
  The game looks for the file next to the program you start, not in the folder a shortcut or Steam starts it in,
  so shortcuts and Steam entries keep working. Where to put it:

  Download            Put portable.txt next to          Data goes in
  Windows             bots.exe (the install folder)     bots-data in the install folder
  Linux .tar.xz       bots                              bots-data in the unpacked folder
  Linux .AppImage     the .AppImage file itself         bots-data next to the .AppImage
  (and Steam Deck)
  macOS               Skullburglar.app, same folder     bots-data next to the app (never inside it)

  bots-data holds user (saves and bots.toml), cache (shader cache), logs, game (the game files), and the
  save-backups and crashes folders. In portable mode the launcher installs the game files into bots-data\game by
  default. If this computer already has them (installed for the normal Skullburglar), the launcher offers to copy
  them there: the copy leaves the original alone, shows its size and your free space, and can be cancelled. "Not now"
  is remembered; the Game files section keeps a "Copy from the shared folder" button, and "Use it where it is" if you
  would rather keep one shared copy outside the portable folder. A game folder you chose in the launcher is kept,
  and so is a game folder next to bots from an earlier version (not on macOS or the AppImage).

  To use a folder of your choice instead (for scripts, or Steam's Launch Options), set the environment variable
  BOTS_DATA_DIR to it, for example BOTS_DATA_DIR=/mnt/games/bots %command% in Steam. It beats portable.txt, and it
  holds the same layout (user, cache, logs). Command-line options like --user_data_root still win for what they name.

  On an SD card or USB drive the launcher offers this itself: the first time it starts from removable storage on a
  computer with no Skullburglar install, it asks "Keep everything on this drive?". Yes makes portable.txt for you and
  restarts into portable mode (your saves are then on the drive too: keep a copy of bots-data\user); No keeps the
  normal folders and doesn't ask again. In portable mode nothing is written outside the folder, except what the system
  keeps for every program: the graphics driver's shader cache, the macOS Metal cache, Windows Firewall rules, and
  Steam's own shader cache for a Steam shortcut. See docs/FILES.md.

  The folder must be writable. If it isn't, the game says so and doesn't start; it never saves somewhere else
  quietly. Existing saves don't move by themselves: to take them along, copy the contents of your current saves
  folder (listed under "Saves, settings") into bots-data\user before you first start in portable mode. On macOS, an app opened straight
  from the Downloads folder may run from a temporary read-only copy that can't see portable.txt: drag it somewhere
  first. The Windows setup, the launcher's updates and the Linux updater all leave portable.txt and bots-data alone.

The full list of folders (shader cache, save backups, crash archives, registry and Start menu entries, phone and TV
apps), how to move everything to another drive, how to back up your saves and how to uninstall completely is at
https://github.com/nlwstein/skullburglar/blob/main/docs/FILES.md

Updating: the launcher's "Update now" button does it for the Windows setup, the macOS app, the Linux AppImage and an
unpacked Linux .tar.xz (the folder is swapped as a whole; the game folder, logs and any files you added stay). Otherwise,
or if you prefer, replace the AppImage, folder or app with the new version from https://skullburglar.stz.sh. Game
files, saves and settings stay.


Uninstalling
------------

Windows  Settings > Apps > Skullburglar > Uninstall.
macOS    Drag Skullburglar from Applications to the Trash.
Linux    Delete the AppImage or the unpacked folder.
Steam Deck  In Steam: the game's gear icon > Manage > Remove non-Steam game from your library, then delete the
            .AppImage (in Desktop Mode).

That leaves the game files and your saves (and, on Windows, the logs folder). Delete the folders listed under "Where things are kept" to
remove them as well: on the Steam Deck and Linux, ~/.local/share/bots-recomp (the game files),
~/.local/state/bots-recomp (the AppImage's logs) and ~/.local/share/bots (saves, settings, shader cache). Back up the
saves folder first if you might play again. (In Desktop Mode, Ctrl+H shows those hidden folders in Dolphin.)


Reporting a problem
-------------------

Check the open issues at https://github.com/nlwstein/skullburglar/issues first: if your problem is already there,
add a comment to it. Otherwise open an issue with your platform, GPU, what you were doing and the newest log file
(plus the .dmp on a Windows crash).


About
-----

Downloads and news: https://skullburglar.stz.sh. Source: https://github.com/nlwstein/skullburglar (BSD 3-Clause).
THIRD-PARTY-NOTICES.txt lists the other software included and its licenses.

An unofficial fan project, not affiliated with or endorsed by 50 Cent, the game's developer or publisher, or
Microsoft. All trademarks belong to their owners.
