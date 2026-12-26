# Troubleshooting

What the launcher and the game say when something is wrong, and what helps. The words in quotes are the messages' own, in English; much of the launcher and the menu shows them in your language.

The game's messages are in `run.log` and `run-errors.log` and the build's in `build.log`, all in the `work` folder: in the download's folder on Windows and Linux, in the data folder on a Mac. On Android, **Save troubleshooting log** in the app collects them.

The data folder, with the saves, the settings (`captaintoad.ini`) and the game's own log (`captaintoad.log`), is `%LOCALAPPDATA%\qilin\captaintoad` on Windows, `~/.local/share/qilin/captaintoad` on Linux and `~/Library/Application Support/qilin/captaintoad` on a Mac. **Open the data folder** in the settings (F1) opens it.

## Your game files aren't accepted

| Message | What to do |
|---|---|
| "no prod.keys was found" | Put your console's `prod.keys` (and `title.keys` for eShop copies) in the folder you chose, or in a folder named `keys` inside it. |
| "This folder has the game but not its 1.3.0 update", "This folder has the 1.3.0 update but not the game itself" | Both are needed, in the same folder. |
| "doesn't decrypt with your keys" | The keys are another console's, or the file is damaged: dump it again. |
| "its contents are in the cloud (OneDrive)" | In Explorer, right-click the file, choose **Always keep on this device** and wait until it is there, or copy it to a folder outside OneDrive. |
| "another program holds it" | The file is still being downloaded or copied. Wait for that. |
| "macOS didn't allow it" | System Settings, Privacy & Security, Files and Folders: allow the app the folder. Or move the files to another one. |
| "ends early: it may be an incomplete copy" | Copy or dump the file again. |

## The game doesn't build

| Message | What to do |
|---|---|
| "the drive is full", "Building the game needs about" | Make room on the drive named, or move the whole download to another. What was compiled is kept. |
| "ran out of memory", "out of memory" | Close other programs, then **Try again**: it goes on from the files already compiled. |
| "This download is incomplete", "the download is incomplete" | An antivirus program may have taken a file, or the zip was opened without unpacking all of it. **More**, **Repair this download**; or unpack it again. |
| "an antivirus program or a rule on this PC blocks it", "The antivirus program took it for a virus" | The game is made on your computer, so no antivirus program has seen it before. If you trust the download, allow its folder in that program (Windows Security: Virus & threat protection, Manage settings, Exclusions). |
| "Smart App Control" | It refuses programs that nobody has signed, and has no exception for a single one: it can only be turned off as a whole, and that protects the whole PC, so it is for you to decide. |
| "Its path is too long for Windows", "which can be too long for the compiler" | Move the download to a short path, such as `C:\Games`. |
| "This folder is in" (OneDrive and the like) | Move the download somewhere that isn't synchronised. |
| "the download is on a drive that no program may be started from" (Linux) | The drive is mounted `noexec`, or is FAT, exFAT or NTFS. Unpack the `.tar.gz` again in your home folder. |
| "this system can't start programs made for others" (NixOS) | Start the launcher in `steam-run`, or set up `nix-ld`. |
| "Building the game needs Apple's command line tools" (Mac) | Install them with the button there, then **Check again**. |

Anything else: **Build again from scratch** compiles everything anew. If that fails too, send `build.log`.

## The update doesn't finish

| What you see | What to do |
|---|---|
| "Unpacking and installing..." stays for more than some minutes (0.5.0's launcher does this) | The new version is in place already, only the launcher doesn't come back. End it (Task Manager on Windows, the system monitor on Linux, Force Quit on a Mac) and start it again. |
| "The download failed", "The download size differs from the published size" | Nothing was changed, and the version you have still plays. Try again, or get the new version from the release's page and unpack it over the folder (on a Mac, drag the app onto Applications and click Replace). |
| "Can't move the kit folder aside" | A program has a file of the download open: a build, the game, an antivirus scan. Close it and try again. |
| The computer went off meanwhile | Start the launcher: it puts back what it had moved. If only a "Play Captain Toad" file ending in `.exe.old` is left, unpack the new download over the folder. A folder beside it with `.qilin-update-` in its name can be deleted once the game plays. |

Your saves, settings and mods are in the data folder, which no update touches. The first **Play** after an update builds the game again, which can take as long as the first time; the game built before is kept until then.

## Nothing happens when you open it

- **Linux:** run `If nothing opens.sh` in the download's folder: it says why. Or, in a terminal there, start `./"Play Captain Toad"*` and read what it says. "Permission denied": `chmod -R u+x .` there, or unpack it on a Linux drive. A line with `GLIBC_`: the system is older than the download is made for (glibc 2.35: Ubuntu 22.04, Debian 12, SteamOS 3).
- **Mac:** the first time, macOS stops an app that isn't signed by an Apple developer account. System Settings, Privacy & Security, **Open Anyway**. "macOS runs this app from a read-only copy": drag it onto Applications in the Finder and open it there.
- **Windows:** "Windows protected your PC": **More info**, **Run anyway**.

## The game doesn't start

| Message | What to do |
|---|---|
| "no Vulkan loader was found", "the Vulkan loader is older than 1.3", "no GPU here has what the renderer needs" | Install the newest driver for the graphics card from its maker; on Linux, the packages the message names. |
| "This account may not use the graphics card" (Linux) | Add your account to the groups `render` and `video` (`sudo usermod -aG render,video $USER`), then log in again. |
| "the game finds no desktop to open its window on" (Linux) | Start it from the desktop, not over ssh. |
| "The game is running already" | Another copy plays. If its window is nowhere to be seen, end it in the system's list of running programs. |
| "layout.txt's romfs", "are not complete" | The extracted game was moved or partly deleted, or its drive isn't connected. Connect it, or choose your game files again and build. |
| "The game's shaders are missing" | **Build again from scratch**. |
| "can't create the folder for the saves and settings" | The drive is full or gone, or the folder can't be written to. |
| "Mandatory ASLR" (Windows) | Follow the steps in the message: the setting puts the game's memory where it can't be. |

A setting that makes the game unplayable: close it and rename `captaintoad.ini` in the data folder. It starts with the default settings.

## Steam Deck

Build the game once in desktop mode, plugged in, then **Add to Steam** and play from the game mode. If the buttons do nothing, choose the **Gamepad** layout in Steam's controller settings. An SD card works if the Deck has formatted it itself.

Movement looks uneven: the game draws 60 pictures a second. In the Quick Access menu (the ... button), under Performance, set the frame limit or the refresh rate to 60; a Deck with an OLED screen runs at 90 otherwise. To type a player's name there, press Steam and X for the keyboard.

## Picture, sound and controllers

- **Slow or uneven:** F3 shows the frame times. Settings, **Display**: a lower quality. "is a software renderer" in the log means that the graphics card's driver is missing.
- **The wrong graphics card draws** (a laptop with two): settings, **Display**, **Graphics card**. It changes at the next start.
- **The picture is wrong:** tick **Original** on the same page. If the fault goes, one of the settings there causes it.
- "sound unavailable": the computer has no sound device just now, and the game goes on by itself when one is there. Choose another under **Sound device**.
- "but this account may not read it" (Linux, a controller): install your distribution's `steam-devices` package, then connect the controller again.

## Reporting a problem

**Copy details for a report** in the settings puts the version, the graphics card and the changed settings on the clipboard. If the game stopped, **Save crash report** in the launcher packs the logs into one file. Say in which course it happened, and whether it happens again there.
