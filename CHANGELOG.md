# Changelog

All notable changes to this project are recorded here, newest first. Past entries are never rewritten.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow [Semantic Versioning](https://semver.org/spec/v2.0.0.html):

- **0.x.y** while the recompilation is being built. A **minor** bump (0.**x**) is a milestone, for example the game starting. A **patch** bump (0.x.**y**) is a fix.
- **1.0.0** will be the first build that plays Captain Toad: Treasure Tracker end to end.

Each release is a git tag (`vX.Y.Z`) with a matching GitHub release. The version is set once, in `project(... VERSION ...)` in `CMakeLists.txt`.

## [Unreleased]

- This update builds the whole game once more, which takes as long as the first time; your saves and settings stay as they are.
- A save you imported is no longer put in place a second time, over what you played since, when its waiting copy couldn't be removed.
- Copying a player takes the newest save along also when the last saving was interrupted.
- A settings file you edited while the game ran is never written over when your version can't be kept beside the new one.
- After a graphics driver update or crash while you play, the game waits until the card can be used again instead of ending with an error, and its window can be closed meanwhile. More of what the game had drawn before and still shows comes back then, instead of staying black.
- The camera moves evenly at high frame rates also when the game has to catch up.
- With the scaling "Stretch", the internal resolution follows the window's whole height, also in a window of another shape than the picture's.
- Quick presses are no longer lost when keyboard and controller play as two players.
- The button that stays pressed and the pointer's button, held while the window loses the focus, no longer count as pressed again when it is back.
- A controller the game takes for another kind than before stops rumbling.
- Android: when another app's window (a floating panel, a chat bubble, the other half of a split screen) keeps the focus, a touch on the picture goes on with the game, and the picture says why it stands still.
- Android: after a quick switch to another app and back, the picture goes to the new surface the system gives the game.
- The window made larger while the game loads (F11, for example) no longer ends the game for want of texture memory.
- A window whose picture stays black: closed within a minute, the next start leaves other programs' overlays and recorders out of the game.
- A display that is unplugged or a graphics driver being changed, so that the window can't be drawn into for a moment, no longer ends the game.
- When the graphics card stops answering, the log says why where the driver tells.
- Less work for the processor in each picture, in many places.
- PNG textures of a texture pack load faster, and work in very deep folders on Windows.
- Sound: when the system changes to another playback device (a Bluetooth headset connecting), the game no longer stands still until that one is open.
- Steam Deck: in game mode F11 leaves the game over the whole screen, the screen's refresh rate is left to game mode, and playing there no longer switches the settings to full screen for the desktop.
- Setting the game up in Recomp Launcher, or with `--setup`, says at once, not minutes later, that Vulkan 1.3 or room on the drive is missing. A folder with too long a path is named as the reason when a build fails.
- Linux: started by a program that is an AppImage, the launcher no longer takes that program's libraries for a missing graphics driver.
- Linux: the game is compiled for one C library version (2.35) instead of your system's own. It keeps starting after Bazzite, Silverblue or SteamOS go back to an earlier image, and inside a Flatpak's or Steam's container.
- Linux and Steam Deck: the downloads read Nintendo's Switch 2 controllers by USB cable, with their motion (they need the system's libusb, and leave to open the controller, which the `steam-devices` rules give).
- The launcher says where the unpacked game and the compiled files go as you choose your game folder, and lets you pick another folder there.
- Reports leave out your account name in Windows' short form (`ALICES~1`), where the home folder is reached by a link, and where the name has accents, too.
- When the game froze and Windows closed it, the launcher says so.
- "This download is incomplete" is said only when a file is gone. A file that an antivirus holds for a moment is waited for.
- The launcher starts faster from FAT and exFAT drives (many USB sticks and cards): the game's files are no longer read whole each time.
- Files that Finder or Explorer leave in the download's folder no longer have the game built again.
- The first press of Enter, or of a controller's A, does what the menu's highlighted button says, in its questions too, and a key held since the game answers nothing. It did nothing where a mouse or the program itself had opened the question. The same goes for the launcher.
- Launcher 48: moving the files folder, or unpacked discs, to another place no longer loses the rest of a file the drive couldn't read to its end. Such a file stays where it is, and the launcher names it.

## [0.6.1] - 2026-12-27

- Linux, Mac, Android and iPad: the game could end, rarely and on a busy device, when two of its threads wrote to the same piece of memory at the same moment and one of them was held up for more than a tenth of a second.

## [0.6.0] - 2026-12-27

- The game needs less of the processor: calls inside it and into its libraries find their target sooner, and registers that are kept anyway are no longer copied. The busiest thread took about 8 % less time in a boss course.
- The graphics card has 3 to 17 % less to do for the same picture (measured in four courses on a GTX 1080 Ti).
- What the draws read most often lies in the graphics card's own memory now: another 10 to 14 % less for it to do at 720p (the same four courses and card), and 11 % with FSR 3.
- On slow drives the next course is read while you play the one before, so it loads sooner.
- Your save can be imported, exported and backed up again. Every save the game writes was taken for too large.
- A damaged save is replaced at the start by the save before it or the newest good backup, and kept as a backup itself.
- A power cut while the game saves, or a data folder copied only in part, no longer costs the save: half a save never takes the place of a whole one.
- The game says on the screen when it can't save, and whether the disk is full; your last save stays as it was.
- A save that couldn't be written is tried again every few seconds, so it is kept as soon as there is room or the drive is back, without waiting for the next course.
- If the disk is still full when you leave the game, or it is ended, your last save is kept all the same.
- When the graphics card is too slow for the picture as it is set, the game says once which setting makes it smoother.
- New setting "Keep step with the display", off at first, beside the frame rate: on a display that runs at 59.94 or 60.05 Hz, say, no picture is shown twice or left out any more. The game and its sound then run up to 0.5 % faster or slower than the original.
- New setting "Enlarge the picture in one step", off at first, on the Display page: the finished picture goes to your display's size at once, not to 1080 lines first. Sharper on displays of 720, 800 or 1440 lines, and one draw over the whole screen less for the graphics chip.
- On phones whose graphics chip can do it, the ground shadows no longer make it store and read back the whole picture several times a frame. A setting turns it off.
- When the graphics card runs out of memory, the picture is started again and the course goes on, where the game used to end.
- A save that couldn't be read is never saved over: it is kept whole beside the new one, under Import save, and the game says its name, then and at the next start.
- With a full disk the game still opens with your progress, and saves again once there is room.
- The newest backup is the one made last, also when the computer's clock was wrong or set back.
- The launcher's download line and building time are wholly in German, French, Spanish and Italian. The time left was in English.
- The launcher calls a disc image damaged only when it is. A full drive or a folder that can't be written to is named for what it is.
- Windows: a download or update in the launcher that breaks off goes on where it stopped. It began again from the start.
- The launcher finishes an update that was cut off (a power cut, say) the next time you start it, and its leftover folder of over 1 GB is removed. A "Play ..." file to start is always there.
- The launcher's Update button finishes. 0.5.0 still stays at "Unpacking and installing..." when updating to this version, though it is in place by then: end the launcher (on Windows with Task Manager, or restart the computer) and start it again.
- The launcher waits longer for an antivirus that is still reading the game it has just built, and tries once more when one is in the way, where the build used to fail.
- The launcher says so when its folder is on a drive that was taken out during a build, or when the drive with the temporary files is the full one.
- Building leaves less on the disk: the recompiled code goes once the game is built (not on a Mac), and on Linux no second copy of it stays in your home folder.
- "Room on the disk" in the launcher also shows the download itself and what updates that didn't finish left beside it, which can be removed there.
- The launcher's line on which file to choose is in German, French, Spanish and Italian too.
- Windows: a save that a virus scanner, a backup or a cloud folder's program holds for a moment is waited for.
- Linux: the launcher builds the game properly when it is started from another program's AppImage or in a shell with a developer's compiler settings, and gives clearer advice on Bazzite and Fedora Atomic.
- Mac: on Apple's processors, memory the game asks for in small pieces is given. It was refused, and the game stopped with "out of memory" with plenty free.
- iPad and Android: the game pauses when you leave the app, writes what it was still saving before the system may close it, and goes on when you come back.
- iPad and Android: the game pauses when a call or another app comes over it.
- Steam Deck: the game starts full screen in game mode.
- After a crash the launcher offers to save a report: one file to send.
- Android: closing the app leaves the game the time to finish saving.
- Leftover files of up to 100 MB in the data folder, from a game that ended while it saved its compiled shaders, are removed.
- Settings: the keys are named in the menu's language, the choice of the screen the game opens on is called "Monitor", and a section opens with a click anywhere on its line.
- The launcher asks for your game folder, in proper sentences.
- An update no longer asks for 12 GB of free space. Building the game needs about 6 GB free on a computer, and it takes about 3 GB afterwards; updates leave at most 1 GB of compiled files behind instead of 4.
- Linux: building the game takes less time and room.
- The paused game needs less of the processor.
- Android: Play right after leaving the game waits for the last one to end, coming back from the recent apps after an app update takes you to the app's first screen, and the app says in plain words when an SD card is taken out during a copy or the storage is away.
- Dumps in several pieces (a folder of 00, 01 ..., or .xc0, .xc1 ...) are read as they are, and a missing piece is named.
- When the game or its update lies in the chosen folder compressed (NSZ, XCZ) or in an archive, the launcher names that file and says what to do.
- Windows: saves in folders with very long paths are found and brought over.
- Android: after an app update, the app says that the game has to be built again and that saves and settings stay.
- The READMEs and the troubleshooting page say how to update, also by hand, and what to do when an update hangs or fails.
- Linux: a refusal by SELinux or AppArmor is named.
- Settings, Display: "The game goes ahead of other programs" can be turned off, for recordings and streams that lose pictures.
- Who plays, and the players' names, are read whatever editor wrote the file.
- A file with a broken name beside your game files no longer stops the build on Windows.
- Android: a mod or saves file that was only partly downloaded is refused, and called damaged or incomplete in your language.
- Android: copying the game folder goes on where it was cut off, and so does building the game; a build that runs short of memory goes on by itself, and one that failed while the app was closed is told of when it is opened.
- The game's files are extracted, and the shaders built, in folders with a long path on Windows and in folders named in any language.
- When a game file can't be read, the launcher says why: still in OneDrive's cloud, being copied, blocked by an antivirus program. The messages about programs that don't start, a missing Vulkan driver and a folder for the saves that can't be made say what to do.
- A troubleshooting page (docs/troubleshooting.md) explains the messages and what helps.
- Android: a build that is interrupted goes on with the shaders, too, where it was, and a full build takes a little less time.
- Android: if the phone gets hot while the game is being built, the app says so, takes it slower and waits if it has to. The time left is told by the last minutes, and after an update the app says how long the last full build took.
- Android: a copy or build that was cut off no longer leaves files that fill the phone.
- The buttons on the screen fit your thumbs on tablets and folding phones too, never lie over each other, and the small ones are easier to meet.
- A quicker start and shorter waits for courses from hard disks, USB sticks, memory cards and network folders: the game's files are read ahead, in the order they were asked for the last time.
- A pulled USB drive or a network that goes away no longer ends the game: it says so on the screen and goes on when the files are back. A damaged game file is named on the screen and in the log.
- The game holds its frame rate, and its sound no longer breaks up, while other programs keep every processor core busy (its threads go one step ahead of them; `QILIN_GAME_PRIORITY=off` turns that off), and it uses less processor time while it waits for the graphics card.
- The graphics driver is loaded while the window is being made, so the game starts a little sooner.
- Ultrawide: the title, the first picture and the cannon's round sight keep their shape, with more sky at the sides instead of a stretched drawing.
- The menu on small screens and with large letters: names, buttons, lists, explanations and questions stay inside the window.
- The open menu and the touch controls take much less processor time.
- "Over the HUD too" is gone from the anti-aliasing settings: it never did anything.
- From the second start on the shader pack is no longer read whole, only what the start needs of it, and the graphics driver's cache is read while the window is made. A damaged shader is left out and named in the log.
- Creating the game needs less memory, and the game's two parts are recompiled at the same time where the computer or phone has room for it.
- **The game acts on newer input**: while a finished picture waits for its moment, the controls go on being read. At 60 frames a second they were up to 15 ms old when the game used them.
- Windows: a game file, a mod, the settings or the players' names that a virus scanner, a backup or a cloud folder's program holds for a moment are waited for.
- Bluetooth headsets in a call no longer add hiss and whistling to the sound.
- While you are at another window or in the pause menu, other programs go first.
- With two controllers nearly empty, both are named, one after the other.
- **Photo mode** (Display page): the game stands still and you move the camera, without the display over it. A button saves the picture.
- **Playing with one hand** (Controls page): "Left hand alone" and "Right hand alone" set every button for it. A button can stay pressed until you press it again, and the left stick can turn the camera while you hold a button.
- For the eyes: a high contrast menu, a larger pointer, and the shaking of the picture can be turned off.
- A controller that goes away while it rumbles no longer rumbles on when it comes back, and the game says when one was disconnected.
- **Goggles (Labo VR)**: the view follows the head; it was thrown about by the smallest movement.
- No click when the game is paused or closed on a sound device that takes its sound in large pieces.
- FSR 3: effects that read the picture they draw on have the right size with it, and draw the whole of it.
- Phones: the game's compressed textures take less memory on devices without BC formats, and less is written to memory in each picture.
- Phones: 5 to 14 % less is moved through memory for each picture.
- Two players: joining, and joining again, finds both controllers at once.
- Leaving a course above 60 frames a second no longer reads the old course's memory.
- `captaintoad.ini`: settings under a wrong or misspelt heading are read where they belong, and if the file is cut short, the missing ones come from the last good copy.
- Phones and tablets: battery saver, Android's battery mode for games and the iPad's Low Power Mode make the game use its power-saving picture settings, and it gives back spare memory while another app is in front.
- Phones and tablets: the sticks and buttons over the picture go while you play with a keyboard or mouse.
- **Courses begin as soon as they are loaded** (`short_course_card`, off by default): the card with the course's name goes when loading ends, not after 2.5 seconds.
- **Newer controls in every picture** (`late_start`, off by default): with vsync off or a variable refresh, and power to spare, each picture is begun later and shows newer controls.
- The log says where the start's time went and how much memory the game uses.
- Mods work whatever the capitals in their file names, also for the add-on courses; a broken mod file is left out instead of spoiling the game, and a mod that is still packed is pointed out.
- The game says at the start which folders are missing when its files were copied only in part.
- The background blur and the glow are as wide as on the console at every internal resolution, with FSR 3 and with the adaptive resolution too.
- A sharper picture at window sizes that don't divide evenly (many phones and laptops), and on 16:10 and 4:3 screens with the aspect set to the window's.
- On screens wider than 16:9 the cursor and a finger hit what they point at, numbers and signs stand at the things they belong to, and players outside the picture are shown at its edge.
- **Mouse turns the camera** works without the right stick held, also through the captain's eyes and from the mine cart, and a mouse that moves no longer ends a course's opening. **Camera stick sensitivity** changes how fast the camera turns: at its lowest it had switched the stick off.
- Above 100% internal resolution, rays, streaks at bright lights and outlines are as large on the screen as on the console.
- VR: each eye's picture follows the internal resolution.
- The black that closes over a lost try takes as long as on the console at every frame rate.
- In VR the field-of-view setting and a wide screen no longer change the picture made for the goggles.
- Android: the game stays in landscape and fills the whole screen, without the system's bars over it, and isn't restarted when the phone's network, font size or language changes.
- Android: Back up saves holds every player's save, and mods can be added from a zip file, those for the add-on content too.
- On screens wider than 16:9, "HUD at the screen's edges" moves the coins, items, clock and button hints there, fades and round wipes cover the whole picture, and the bars of menus and messages reach both edges.
- Above 60 frames a second coin numbers, the players' signs, the staff roll and the cursor move as smoothly as the picture.
- Aiming with the mouse or the pointer stick stays level however long you circle, adds to a controller's own motion sensors, and works with such a controller connected.
- A setting that can't work with your version of the game is greyed out and says so.
- Android and iPad: the game stands still while another app is in front, and the motion sensors rest. On Android it also pauses for a call and when the headphones are pulled out, and aiming by turning the phone follows your hand more exactly.
- 128 to 160 MB less graphics memory in the courses measured.
- Android: the screen runs at the game's own rate where it can: even at 60 on 90 Hz screens, and easier on the battery.
- iPad: the game's files stay out of the device's backup (the saves are still in it), and pulled-out headphones or a call pause the game.
- Android: creating the game takes less work, and a hot phone compiles fewer files at once.
- Android: the messages about a failed build are wholly in your language.
- Play faster on the same computer: the game's own code keeps far more in the processor's registers and uses its vector instructions, the graphics commands are recorded with a fraction of the work, and the graphics card waits less between passes.
- The settings speak German, French, Spanish, Italian, Dutch, Portuguese, Russian, Japanese, Korean and Chinese, by the language chosen or the computer's, and list each language by its own name.
- Play on a phone or tablet without a controller: sticks and buttons over the picture (`touch_controls`, `touch_size`, `touch_opacity`), gone when a controller connects. A finger drawn over the settings moves the page.
- A Mods page in the settings: tick the mods to play with, move them up or down where two change the same file, and see which one counts (`mods_off`, `mods_order`).
- One click sets the picture's quality: Light, Balanced or Best.
- The settings are easier to use: the Display page is in seven parts, every setting has an explanation, tabs and buttons stay in sight on long pages, a finger moves a page from anywhere, and Ctrl+Page Up and Page Down turn the pages.
- Read the settings from the sofa: larger letters on a big picture, more contrast, and one even font for each line of Russian, Japanese, Korean and Chinese.
- The settings name the buttons as your Nintendo or PlayStation controller prints them.
- An error the game reports is said on the screen, and that there is no shop for add-on content here.
- Internal resolutions of 50 and 75% make the 3D scene lighter for a slow graphics card, larger shadows get the memory they need, and a 2560x1080 picture is drawn in its full width.
- The first window is as large as your desktop's scale asks, starting the game twice brings the running one to the front, and Windows no longer goes to sleep while you play with a controller.
- Turning the camera with the middle mouse button no longer stops at the edge of the screen.
- One controller that a helper program shows twice joins once. Motion aiming is right from the moment a controller connects, however it is held.
- Where graphics memory runs out, the game lets go of what it doesn't need just then and goes on. Less work for phones' and tablets' graphics chips: pictures stay compressed, and the picture is changed over in fewer steps.
- Import a save from any emulator installed as a Flatpak (Steam Deck), and choose another save when the first import was damaged.
- Some 54 MB less memory and less to read at the start: Chinese and Korean fonts are only loaded where the game has such text.
- Full screen at another refresh rate stays when you click on a second display (Windows).
- Moving the sound balance no longer crackles.
- Windows: a direction held while the window is dragged by its title bar is let go, so Toad no longer walks on by himself.
- A game left alone for half an hour, or minimised, lets the computer go to sleep as its owner set it.
- The settings keep clear of a phone's notch and rounded corners, wrap long texts on a narrow screen, and say on the spot what became of a button you set.
- The settings' Portuguese is Brazil's throughout, and the Spanish, Italian, Dutch and Russian texts call each thing by one name.
- The Windows and Linux downloads unpack to far fewer files: what building this game never reads is left out.
- SMAA at 4K takes 17 MB less graphics memory.
- The mouse pointer leaves the picture while you play with a controller, and the screen may switch off when the game is left on pause.
- The window opens where you last had it, also after quitting in full screen, and always fits the desktop.
- A data folder that can't be written, or a disk almost full, is said at the start instead of at the first save.
- Linux and Mac: when the game can't go on, a dialog says why, and the crash report names what led to it; a third Ctrl+C ends a game that hangs.
- A covered or minimised window keeps its speed and its sound on Windows 11 and on a Mac.
- Android: the first build uses more of the phone's cores for its whole length, shows how far it is and how long it still takes, can be stopped from the notification, and goes on where it was when it stopped.
- Android: the app says in your language what is missing in the chosen folder, finds the game one folder down, copies only what the game needs, and takes less storage. It follows the phone's dark setting, fits tablets, and asks before it builds on a low battery.
- Turn the sound off and on without losing your volume (`muted`); louder or quieter turns it on again.
- Settings are kept two seconds after a change, not only when the menu closes.
- The **Stick press threshold** reaches the game now.
- `--set` and `TOAD_SET` work for every setting and take names with any letters; the settings mark what the command line holds.
- No click when a sound goes on after a pause, when a streamed sound is late, or when the game goes to the background or the sound device changes; no crackle in Night mode on sudden loud sounds.
- Quiet volumes sound cleaner: the sound goes to the device without being rounded again.
- A write-protected save no longer keeps the game from saving, and the import list shows when each save was made.
- Short knocks of the controller's rumble are no longer lost between two pictures.
- Show Chinese, Japanese and Korean text with any font of the computer's that has the characters.
- Test the controllers on the Controls page: sticks with their dead zone, triggers and buttons as they are now, the battery, and a lit row for each control that is held. If you want, the game says when a battery is nearly empty (`battery_warning`).
- Fast forward while a button of your choice is held, and a button for the settings (`fast_forward`, `settings`; none at first). The controller's Share or Capture button saves a screenshot (`screenshot`).
- Hold a button for a picture without the HUD, turn the volume up, down and off with buttons of your choice (`hide_hud`, `volume_up`, `volume_down`, `mute`; none at first), and choose how fast fast forward is (`fast_speed`). Fast forward and the hidden HUD can also be switched with one press instead of held (`switch_held`).
- Play from a cartridge's image (XCI) as well as NSP files, and from one file that holds the game with its update and add-on content. Your game files are extracted on several threads.
- Restart the game from the settings where a change needs it.
- If you want, the start also prepares the effects no recorded run has met, for fewer hitches on a first visit to a course (`prepare_all`).
- Back up the save with a button in the settings, which also say when the game last saved.
- The frame-time overlay shows what the graphics card and the drawing take, or if you want the frame rate alone (`overlay_simple`).
- Buttons put the sound, and the sticks, touch and camera, back to their defaults, and one clears the graphics cache after a driver went wrong.
- Colours: brightness, contrast, gamma and saturation, and an aid for weak red, green or blue vision (`brightness`, `contrast`, `gamma`, `saturation`, `colour_aid`).
- Above 60 frames a second, move the characters and objects between the game's steps too, not only the camera (`interpolate_models`; off at first).
- At 30 frames a second, a model is no longer written over while the picture before is still being drawn from it.
- Windows: far less work for the processor, so a quieter computer and a longer battery: the game kept a whole core busy with waiting.
- Windows: the models a course shows stay on the graphics card instead of being sent there again for every picture (some 8 MB each), which leaves both processors time for more pictures.
- The start and every course load are quicker: the game's packed files are unpacked by the runtime (twice as fast),
  read straight into its memory, shaders are recognised with the processor's own instructions, and what the
  start needs is read while the window is made.
- Less work for the processor to hand a picture's drawing to the graphics card, which counts on phones and at high frame rates.
- The window closes at once when you quit, while the graphics cache is still being saved behind it.
- One copy less of every picture on its way to the screen, which counts most at 4K.
- Several players on one computer, each with a save of their own: added, named and chosen in the settings, with an empty save or a copy of yours (`--player` for one run). Your save stays where it is.
- Turn the music and the sound effects up and down on their own (`music_volume`, `effects_volume`).
- Sound: Mono for one earbud, a balance between the sides, and a Night mode that evens out loud and quiet moments (`mono`, `balance`, `night_mode`).
- Keep playing when the graphics driver stops or is updated during the game: it starts drawing again where you were instead of ending.
- Hear quiet sounds without a rasp below full volume, and no short hold-ups when many sounds fade out.
- Keep a controller's gyroscope from drifting: its own slow turn is measured while it lies still.
- Show Chinese, Japanese and Korean text with the computer's own fonts where it was empty boxes, and read font collections (`.ttc`).
- Give graphics memory back when anti-aliasing or upscaling is switched off.
- Keep the last good settings beside the file, and use them if a power cut damaged it.
- Say at the next start why the last game stopped, on Linux, a Mac and Android, and which file has the rest.
- F9 and F12 screenshots are compressed (25 MB became 2 to 8 at 4K), and say why one can't be saved.
- Extract the game several times faster where the processor has AES instructions, say first whether the drive has room, and read the shader archives in a third of the time.
- Android: the app speaks German, French, Spanish, Italian, Dutch, Portuguese, Russian, Japanese, Korean and Chinese; the game is compiled for this phone's own processor; Free up space removes the game and keeps the saves; the troubleshooting log holds the last game, the one before and the build.
- Replace files of the game with your own: put them in `mods/<name>/romfs/` in the data folder. Nothing of the game is changed, and `TOAD_MODS=0` starts without them.
- Phones and tablets: the device's own gyroscope aims while you play with the controls on the screen, as a Switch in the hands does (**Motion controls** turns it off).
- Android: add and remove mods and copy the game's screenshots to the gallery from the app.
- Android: the phone's own motor plays the game's rumble while you play with the controls on the screen.
- Fewer and shorter hitches the first time a course is played: the start prepares what 52 courses need of the graphics card's programs (it was the first few minutes' worth), and those still missing are compiled side by side instead of one after the other.
- Objects no longer stay invisible until the next start when the graphics card ran out of memory for a moment while they were prepared.
- Taking a controller away stays so while a button on it is still held.
- Less memory held while playing: the translated shaders stay in their file.
- No hitch when large textures are read: they are laid out, and decoded where the graphics card can't, on several cores and straight into place.
- The camera's zoom moves as smoothly as the rest of the picture above 60 frames a second.
- Android and iPad: at frame rates above 60 a device that gets hot goes back to 60 pictures a second until it has cooled.
- Show the colours of 16-bit textures as on the console: red and blue were swapped, which a rainbow glow (around the moon in 4-4, for one) showed.
- Say in a box why the game can't start when its folder was moved or its shaders are missing: before, a window came and went, or stayed black.
- Turn the pages of the settings with a controller's LB and RB.
- Bind the mouse's middle and side buttons and its wheel to any control.
- No quick press of a button is lost while the game is busy: it stays held until the game has seen it.
- Use a mod as it was downloaded for the console's custom firmware, however deep its `romfs` folder lies, and say when none of a mod's files belongs to this game.
- Linux: the game's window has an icon.
- Keep the controls working after the settings were closed with a worn stick or trigger that never comes to rest.
- The log says when the game was started, and what every thread was doing when it hung.
- Of the copies of the save made at the start, the last one of each of the seven days of play before the newest ten is kept too, to choose from under Import save.

## [0.5.0] - 2026-12-25

- Play at the right speed when the computer can't hold 60 frames a second: at the default frame rate the game went into slow motion; now a late frame makes the steps it missed, as it already did at every other frame rate.
- Draw the glow around bright things as wide as on the console at an internal resolution above 100%; it shrank as the resolution grew.
- Windows: signing out, restarting or shutting down with the game open ends it properly too, the save and the settings written first; a cancelled sign-out leaves it running.
- A crash waits, two seconds at most, for a save or the settings being written at that moment, which were lost with it.
- Keep playing when the graphics driver refuses the window's images for a moment (a screen changing mode, another program in full screen): asked again for ten seconds.
- Keep playing when another program has filled the graphics card's memory for a moment: what isn't needed is given back and the work tried again for three seconds.
- No crash when the memory for FSR 3 runs out just as it starts: it is tried again at the next picture.
- Save the settings over a file marked read-only (copied from a disc or another PC) on Windows.
- Say in the log that a graphics card's driver is missing when the processor has to draw everything, and don't stop the game for being slow at it.
- Keep a Mac's Retina resolution in full screen when the refresh rate is changed for even frames.
- Pause after a laptop's modern standby on Windows too: the game waits when the screen was turned off (`pause_asleep`).
- Keep the game running smoothly while a sound device is opened (a Bluetooth headset waking up), and open another at once when one fails, instead of a second later.
- A CRT television look for the picture, with its lines and stripes to adjust (`look`, `scanlines`, `mask`; plain at first).
- One button puts the picture's settings back to their defaults, and the buttons that put the controls back ask first.
- Save a screenshot from the Console page of the settings, and try the rumble beside its strength.
- Linux: the settings name a controller that is connected but that your account may not read, and say what to install.
- Android: the copy of your game and the build go on while you use another app or the screen is off, with their progress in a notification and a Stop button, and it says when they are done.
- Android: a build compiles as many files at once as the phone's memory holds, and keeps what it has compiled: a build that was stopped, or one after an update, goes on from there. A compiler Android ended for want of memory runs again on its own.
- Android: say before the copy or the build when the device hasn't the room for it, and before the copy when the folder chosen isn't the game's.
- Android: a folder kept online is waited for until its list is whole, and a file that arrives cut short is named, instead of a damaged copy.
- Android: say why the game ended when it stopped by itself, save the newer of the build's and the game's log, keep the app's screen clear of the system bars on Android 15, and give the app its icon.
- Mac: Finder says itself that macOS 14.5 or newer is needed, instead of a build that fails.
- The Linux downloads are smaller, and their README says how to play on a Steam Deck.
- The launcher is new (40): the big files can go to another folder or drive, split game files are joined, the window speaks German, French, Spanish and Italian, and a stopped download goes on where it was. The first start after this update compiles the game once in full; later updates compile only what changed.
- Remember the window: its size, place and whether it was maximized are there again at the next start (`window_width`, `window_height`, `window_x`, `window_y`, `window_maximized`).
- Keep the game running while its window is moved or resized on Windows.
- Say why the game stopped: every crash, abort or unhandled error is written to the log with its kind and place, and on Windows a game started by a double click shows the reason in a box instead of just closing.
- End the game cleanly on Ctrl+C, when its console window is closed or the session ends: a save being written, the settings and the pipeline cache are finished first.
- Wait up to two seconds and try again when the system is short of memory for a moment, instead of stopping.
- Leave the time the computer slept out of the game's clock.
- Start without other programs' Vulkan overlays after a start that never showed a picture. `QILIN_VULKAN_LAYERS=off` or `on` decides it by hand.
- Try the next graphics card when the best one's driver can't start, and say in the settings and the log why the card you chose isn't in use.
- Bring the picture back after the window's surface is lost, and say in the log when no picture reaches the window.
- Keep playing without anti-aliasing, FSR 1 or FSR 3 where the graphics card lacks the memory or the features for them; the log says which and why.
- Use immediate presentation without vsync on a variable-refresh display, so the display keeps following the game.
- Change the volume without a hold-up while a sound device (a Bluetooth headset) is still opening.
- After the computer slept the game waits with the settings open (`pause_asleep`, on), and if you want when a controller is disconnected (`pause_on_disconnect`, off at first).
- Keep the controller's Back and Start from the game when they are pressed together to open the settings.
- Bind the extra buttons some controllers have: the share or capture button, the paddles and a pressed touchpad (`Misc`, `P1` to `P4`, `Touchpad`).
- Save a picture with F12 too, unless F12 is one of your keys.
- Show how to open the settings at the first start only.
- Open the data folder, and copy the details a report needs, from the Console page of the settings.
- Keep a copy of the save at each start where it changed, the newest ten of them, to choose from under Import save.
- Don't write the settings file when nothing changed, and keep an edit made while the game ran as `captaintoad.ini.edited`.
- Write the computer, the graphics driver and the settings that aren't at their defaults to the log.
- Tell Linux players in the log when a controller is there but may not be opened.
- Remove the pipeline cache's leftover temporary files after a crash or a power cut.
- Android: back up and restore the saves from the launcher, and open the settings with the phone's Back.
- Keep reading save files while a save is written: a save file opened only to read is opened, measured and read without waiting for another thread's save writes, creates, renames or mount.
- Draw decals and other polygon-offset surfaces as far forward as on the console on GPUs without a 24-bit depth buffer (AMD): where the driver has `VK_EXT_depth_bias_control` the offset is counted in the console's 24-bit steps at every depth; without it, the log says once that near surfaces get less.
- Draw texture borders in the colour the game sets: any colour where the driver has `VK_EXT_custom_border_color`, otherwise the nearest of black, clear and white (a grey or coloured border was white, a half-clear black opaque).
- Keep the game going while the log is written: the console and the log file are written by a thread of their own, so a slow console window no longer holds up the thread logging and every other one behind it. Lines still waiting are written before a fatal error's or a crash's report and at the end.
- Keep reading the game's own files (its RomFS and add-on content) while a save is mounted, written or dropped: each read-only mount has its own lock, so loads and streamed sound no longer wait on save work.
- Keep the picture going when the settings are saved (F3, full screen, closing the settings menu): the file is written on a thread of its own, not the one that presents.
- Keep the game's reads going while another thread opens, lists or closes a game file: the host's open (a cold disk, a virus scanner looking first) no longer holds every other read, streamed sound among them.
- Save the pipeline cache and the log when the app goes to the background on iPad, where it may be ended without another word.
- Keep reading the game's files while a save is written: a commit's copy and syncs, and a file's sync, no longer hold every other thread's reads (its loads and streamed sound) until they are done.
- Save the pipeline cache, and let a save being committed finish, when the game ends the process itself, as closing the window does.
- Write one report when two threads stop at the same moment, not the second one's after the first.
- Play the aux effects' returns (the reverb) in every audio frame again: the game now reads and writes a whole frame of every channel, where only a quarter came back.
- Show only the part of the window the game crops to, and convert integer-to-float vertex formats to floats on every GPU (also those without scaled vertex formats, such as Metal's).
- Write the GPU timestamps the game asks for, so its frame meters read real times.
- Read a single Joy-Con held sideways in its own motion axes, as the console reports them.
- Let the game open paths longer than 260 characters on Windows.
- Answer unknown system calls, service commands and ports with the console's errors instead of success, and check transfer and physical memory mappings as the console does.
- Answer a date conversion of a time the calendar can't hold with the console's OutOfRange error instead of success with an empty date.
- Keep one controller when the game asks the controller applet for single-player mode: the others are disconnected until pressed, instead of the game being told every connected controller plays.
- Follow the console's amiibo (nfp) rules: calls before initialisation answer NfcDisabled, a second search while searching is refused, and a left Joy-Con alone is no reader (in the two-player mode the reader is the right Joy-Con's).
- Refuse NSP, NCA and RomFS entries that would extract outside the output folder or that loop, and report damaged update tables instead of crashing.
- Check the player kit's extracted names, update tables and keys before writing the game, and keep the previous extraction if replacing it fails.
- Keep the Android launcher's progress across rotation, keep the screen on while it works, and explain a missing file picker.
- Report docked and handheld changes to the game with the right applet messages, and choose the game's language from the system language, falling back to its nearest regional version.
- Track a failed save write per file so one bad file no longer blocks or excuses every commit, and finish pending save writes before the game exits.
- Play the 5.1 speaker setting as real surround sound: six channels go to the audio device, which mixes them down itself on stereo outputs.
- Fix clicks when the game re-enables a voice filter or moves a voice to another mix, and report the aux effect's per-frame sample count.
- Refuse save imports that declare more data than the game's 32 KiB save buffer.
- Apply polygon offset clamps and line or point offsets, copy every layer of array and 3D textures with the requested filter, and honour minimum and maximum samplers.
- Draw each picture with less work for the processor and the graphics card, the same picture: what a frame's draws share is prepared once, textures are unpacked in one pass, and the display's passes set up only what changed.
- Keep a texture border's own colour once the graphics driver's limit of such colours is reached, where the same border was already in use.
- Show a cropped window picture whole at internal resolutions that aren't whole multiples: its right or bottom edge could lose a pixel.
- Don't name a pipeline state twice to the graphics driver, which it may refuse, on cards that set blending for each draw.
- Keep the shader cache when a file it isn't made from changes, and say so when a folder of the game's shaders can't be read instead of taking the cache for complete. (The cache is made once more after this update.)

## [0.4.3] - 2026-12-22

- Improve portability of runtime and toolkit tests on Windows, Linux, and macOS.
- Continue to test the native launch and replay in the standard build, and run the inspection commands under AddressSanitizer.
- Redact local profile paths in crash reports and GPU captures.

## [0.4.2] - 2026-12-21

- Include the shader setup helper in Windows, Linux, macOS, and Android player kits.
- Check that packaged shader scripts import their own modules under isolated Python.

## [0.4.1] - 2026-12-21

- Build the shader translator from the same pinned Git commit when the upstream archive is missing.
- Restore standalone Android build checks by linking the runtime file helpers they use.
- Preserve macOS 10.15 compatibility when parking the frame thread.
- Fix shadowing diagnostics in GCC builds of the save and ASTC code.
- Fix MSVC warnings and Linux archive permissions in the test fixtures.
- Use the same streaming checksum helper on Python 3.10 Linux packaging runners.

## [0.4.0] - 2026-12-21

- Inspect a portable replay ZIP directly and report its scene outcomes without unpacking it into the project.
- Check bundle membership against the saved report and reject missing or unrelated files.
- Reject ambiguous or nonportable archive member names and redirected member types.
- Report compressed and uncompressed artifact sizes and enforce an optional read budget.
- Validate archived artifact sizes, screenshot counts, and required screenshot indexes before reading capture contents.
- Revalidate archived capture contents in temporary staging and detect valid replacement images that disagree with the index.
- Allow archive checks to require every recorded scene to have passed.

- Preview minimal or byte-limited profile copies with file counts and size before a replay starts.
- Package a saved replay report with its verified capture artifacts in a portable ZIP.
- Bundle a selected subset of replay scenes and exclude starting profiles and saves.
- Preview bundle membership and enforce an uncompressed size budget before publication.
- Use stable archive ordering, timestamps, and file modes so identical inputs yield identical ZIPs.
- Publish complete bundles atomically without replacing an existing archive.
- Check that artifact identities and sizes stay stable while data is streamed into the bundle.

- Copy only save, recovery, import and settings state when a replay uses a minimal starting profile.
- Enforce a per-repeat starting-profile byte budget before staging and while copying files.
- Keep auxiliary profile data and old logs out of minimal replay copies.
- Reject redirected and special filesystem entries during guarded profile copies.

- Compare saved replay reports and identify missing, newly failing, and regressed scenes.
- Compare repeat coverage between baseline and candidate replay reports.
- Measure median replay duration changes and enforce an optional slowdown budget.
- Compare archived picture hashes for corresponding repeats with bounded frame details.
- Verify both sets of saved artifacts as part of a replay report comparison.
- Filter replay report comparisons to explicitly selected scenes.

- Check required device names while retaining the full device inventory for troubleshooting.
- Check the active SDL video or audio driver against a required driver.
- Validate advertised sample rates and channel counts for named or available sound outputs.
- Check that a controller supports every requested mapping, motion, rumble, or touchpad capability.

- Inventory ExeFS, RomFS, and listed add-on folders without opening their file contents.
- Report file, directory, empty-file, and byte totals for each game layout root.
- Count redirected and special entries separately and avoid descending through redirected directories.
- Verify caller-selected RomFS resource paths and report their sizes.
- Report missing roots, inaccessible scans, and invalid or redirected resource paths together in layout checks.

- Compare aligned PCM16 windows starting at different sample-frame positions.
- Report the left and right positions of changed audio frames and bounded per-channel sample details.
- Count changed audio frames and samples and report the largest above-threshold sample delta.
- Apply an overall changed-audio-frame budget after per-sample amplitude tolerance.
- Measure per-channel interior silence gaps independently of leading and trailing silence.
- Check per-channel silence and full-scale samples against explicit audio budgets.

- Summarize announced and actual replay completion frames from runtime logs.
- Count capture waits, longest reported wait, missing readbacks, skipped pictures, and screenshot budget failures.
- Summarize runtime stub call counts and identify incomplete stub reports.
- Process long logs with bounded line and event detail memory.
- Attach per-repeat runtime log diagnostics to live and saved replay reports.
- Allow replay checks to require a clean runtime completion marker and no unfinished script lines or capture failures.

- Limit the number of PNGs written during a replay capture.
- Limit cumulative encoded screenshot bytes before starting an over-budget image.
- Apply screenshot budgets from native startup flags, environment variables, and the replay checker.
- Preserve published screenshots and continue recording picture hashes after a screenshot budget is exhausted.
- Account for successfully published screenshots only and avoid charging duplicate names within a frame.

- Export live replay scene results as JUnit XML with duration and outcome totals.
- Export saved artifact verification as separate JUnit cases from scene execution.
- Preserve skipped-scene reasons and failure diagnostics in valid XML text.
- Stage JUnit reports before publication and reject an existing destination.
- Verify each saved artifact belongs to its specific replay repeat and reject invalid run durations.

- Run repeat captures concurrently within each replay scene using isolated profiles and outputs.
- Bound the number of queued replay workers and keep reports and canonical capture selection in numerical repeat order.
- Cancel active replay processes promptly on interruption and avoid publishing their unfinished captures.
- Show the effective replay concurrency in dry-run and completed JSON reports.

- Store the encoded PNG size and CRC-32 with indexed screenshot captures.
- Calculate whole-file checksums while streaming single PNGs without buffering an additional full image.
- Detect a same-size replacement PNG when verifying a saved capture index.
- Continue reading earlier screenshot indexes that lack encoded checksums.
- Generate contact sheets in recorded frame order using a validated screenshot index.

- Show which save import will be used when a previous queued copy survives an interrupted operation.
- Expose all save-import staging paths and their validation reasons in optional queue diagnostics.
- Distinguish an incomplete incoming copy from a save that is ready to import, even if its payload already validates.
- Report import staging obstructions without mutating the profile or creating its lock.
- Create a single PNG contact sheet from a replay capture folder.
- Allow an ordered subset of named screenshots and report every placement in pixel coordinates.
- Fit screenshots to configurable tiles while preserving aspect ratio and avoiding unintended enlargement.
- Composite transparent screenshot pixels against the chosen sheet background.
- Validate sheet dimensions and publish only a complete contact sheet without replacing an existing file.

- Merge partial settings files over an existing profile without resetting omitted values.
- Apply multiple settings overlays in command-line order, including older UTF-16 files.
- Validate cross-setting constraints against inherited values before publishing a merged profile.
- Preview which fields a settings merge would change without writing its destination.
- Publish a merged settings copy atomically into a new file and preserve all source profiles.

- Preview fully resolved runtime settings from built-in defaults or an explicit profile without launching.
- Show each value's profile baseline and its winning command-line or environment override.
- Filter a settings preview by section or by changed values.
- Provide an environment-free settings preview for repeatable checks.
- Emit a complete, parseable INI for effective settings and reject incomplete exports when an override is invalid.
- Read runtime setting overrides through a shared Unicode-aware environment path in the preview and the host loop.

- Search terminal control inventories by control and binding names or labels.
- Filter binding inventories to keyboard or controller inputs, including required-binding checks for the selected type.
- Look up which controls use a given key or pad button.
- Group shared bindings and identify each control using that physical input.
- Make shared control assignments fail under an explicit strict option.

- Return specific save validation errors before queueing a rejected file, preserving the existing import.
- Explain why a committed save could not be exported without creating a destination.
- Preview whether interrupted save recovery would install a pending save or restore the previous copy.
- Report abandoned temporary save copies and obstructions in read-only profile inspection.
- Share staging path inspection and recovery decisions between the profile preview and actual save recovery.

- Distinguish missing, unreadable, oversized, malformed, truncated, and checksum-invalid save files.
- Preserve readable save header metadata for diagnostics even when its payload fails validation.
- Expose stable save validation reasons, observed size, and available header fields in command output.
- Identify which input failed and why when comparing save files.
- Report the committed save's validation reason when inspecting a profile.
- Report individual validation reasons for damaged backups in the JSON inventory.

- Approve canonical scene screenshot folders together with their picture hashes.
- Verify approved PNGs, required names, and optional screenshot indexes again after staging while excluding unrelated files.
- Expose screenshot approval counts and destinations in dry-run and JSON reports.
- Compare each new replay repeat against its approved screenshot folder and retain mismatched captures for inspection.
- Support per-channel and per-screenshot pixel tolerances when comparing to approved images.
- Preview expected screenshot folders before launch and reject baseline paths that alias run output.

- Compare two screenshot output directories by filename and report images missing from either side.
- Select individual PNG names within a folder comparison while still requiring them in both folders.
- Report an aggregate changed-pixel budget across a screenshot folder comparison.
- Continue comparing other screenshots after an invalid image and put failures first in bounded details.

- Add an opt-in runtime screenshot index through the startup CLI and environment.
- Record each successfully published screenshot's frame, dimensions, picture hash, and naming mode.
- Reserve new screenshot indexes without overwriting an earlier capture index or its picture hash log.
- Have the replay runner request and expose a screenshot index for each repeat.
- Check screenshot index coverage, line format, dimensions, and agreement with recorded picture hashes.
- Carry the screenshot index requirement into portable replay reports and recheck it during inspection.

- Declare named PNG captures as replay scene requirements and enable capture automatically when required.
- Flag missing and unreachable named screenshot requirements in scene lint.
- Check required named captures against their scheduled picture dimensions when the frame can be resolved statically.
- Carry named screenshot requirements into saved replay reports so relocated captures can be verified.

- Compare the decoded pixels of two replay screenshots instead of relying on picture hashes alone.
- Decode RGB and RGBA PNG captures using all five supported row filters.
- Compare selected screenshot regions while reporting change coordinates in the original images.
- Report the changed-pixel fraction, affected bounds, and per-channel difference statistics.
- Allow screenshot comparisons to ignore alpha, small channel changes, or a specified number of changed pixels.
- Write a separate PNG highlighting differing pixels while preserving an existing destination.
- Validate screenshot data before comparison and use temporary spooled storage for large decoded captures.
- Report mismatched screenshot dimensions before trying to align the pixels.

- Resolve the data profile in a read-only command before starting the game or taking its lock.
- Identify whether the data folder came from the launch argument, a profile environment variable, or the platform default.
- Report expected paths for settings, saves, logs, screenshots, and pipeline files, and detect an obstructed profile path.
- Report the slowest individual replay frames for a selected timing column.
- Compare timing samples by exact frame number and report ranked increases and average paired changes.
- Enforce a per-frame timing regression ceiling and identify the worst offending frame.
- Distinguish unavailable timing samples from zeros in per-frame comparisons and require comparable coverage for budgets.

- Inspect pipeline manifests for duplicate programs, states, and draws and report entries that are never referenced.
- Check whether each pipeline manifest shader reference is present in the supplied pack index.
- Check manifest shader stage slots against each record's stage header without decoding shader code.
- Merge multiple pipeline manifests while preserving first-use order and remapping duplicate entries.
- Validate every input before writing a merged manifest and preserve an existing destination.

- Inspect driver-cache files and pipeline journals without opening a Vulkan device.
- Report driver-cache wrapper versions, stored sizes, payload sizes, and adapter metadata.
- Describe a pipeline journal's intact prefix, dynamic state capabilities, and rejected records without rewriting it.
- Retry incomplete Vulkan cache reads and preserve the previous complete cache when retries remain incomplete.

- Validate a shader-pack index directly from the terminal without starting Vulkan or the game.
- Check shader-pack records one at a time without filling the renderer's shader cache.
- Report shader stages, byte totals, record sizes, and limited malformed or unreadable record offsets.
- Preview shader pack freshness, input counts and job reuse without creating files or downloading a translator.
- Explain shader cache misses by build input, pack identity, and stamp condition.
- Force shader translation to rerun while retaining a compatible extracted job cache.
- Publish the shader pack and its build stamp together with rollback to the previous pair on failure.
- Reject invalid thread counts before invoking shader tooling.

- Target a specific texture mip and array layer in a render dump request.
- Report invalid watch, mark, and texture dump selectors with the responsible environment setting.
- Deduplicate repeated texture diagnostics and shared dump names before allocating readback resources.
- Bound the total staged texture readback bytes per present and report requests skipped by the configured budget.
- Release pending diagnostic readbacks if the renderer exits before writing a present's dumps.

- Measure nearest-rank p95 and p99 times in the live rolling frame history.
- Measure successive frame-interval changes while excluding transitions across presentation gaps.
- Count intervals exceeding a configurable frame-time budget without changing averages or low-FPS calculations.
- Show percentiles, interval changes, and frame-cap budget misses in the live frame-time overlay.
- Scale the frame-time graph to recent performance and show the configured frame-cap target as a reference line.

- Check committed Git trees for disallowed repository content independently of staged or working-tree files.
- Report repository content violations and scan counts as JSON without including file excerpts.
- Limit explicit inspections to selected repository-relative files or directories and report filters with no matches.
- Reuse bounded immutable Git blob scanning for revision and index checks and avoid duplicate working-tree scans.

- Queue the newest valid local save backup without guessing from file timestamps in shell scripts.
- Select a local backup by its exact folder name or unique label and reject ambiguous or damaged choices.
- Include a stable backup folder name in the structured backup listing and honor the empty-only queue guard when restoring.
- Export just the canonical input mappings to a new settings file without carrying unrelated preferences.
- Load alternate input mappings for one run with command-line precedence over the wide-path environment setting.
- Keep runtime binding overrides out of the saved settings and display the effective mappings in the Controls tab.
- Disable editing alternate mappings in the Controls tab while keeping its filtering available.
- Identify the active bindings source when logging unknown keyboard names.
- Emit structured per-function measurements and aggregate statistics from both benchmark modes.
- Retain interrupted and invalid benchmark records in reports without counting those timings as measurements.
- Reject incomplete or repeated benchmark protocol markers rather than silently accepting a partial record.
- Compare saved benchmark reports with explicit coverage diagnostics for missing and renamed functions.
- Apply independent total and per-function optimized timing regression budgets to matching benchmark reports.

- Include save versions and declared, stored, and padded sizes for both files in structured comparisons.
- Count changed save header and data bytes while excluding the derived checksum and storage padding.
- List a bounded number of contiguous difference ranges in a validated save comparison.
- Provide structured success and failure responses for queue, cancel, backup, and export save operations.
- Guard queued imports under the profile lock so an empty-only queue request preserves ready and incomplete imports.
- Report a blocked save profile lock in JSON while retaining its distinct exit status.

- Save an optional versioned replay report alongside captures with scene outcomes and per-run artifact metadata.
- Publish replay reports through staging and reject blocked report paths before starting a capture.
- Inspect saved scene results and counts after a replay output folder has been moved.
- Verify recorded hash, PNG, WAV and timing artifacts against saved sizes, frame coverage and screenshot counts.
- Reject redirected or invalid artifact paths during saved replay verification.

- Expand selected replay scenes to include all prerequisites while preserving their configured order.
- Preview replay launches and starting profiles without running the executable or touching the output folder.
- Identify missing reused save folders, unavailable expected files, and obstructed output paths in replay plans.
- Show effective replay timeouts and fixed or conditional end frames in the run plan.
- Include prerequisites when listing selected scenes and exercise fresh save handoffs in the live-run test fixture.

- List mapped and unmapped controllers without initializing a game window or Vulkan.
- Include controller vendor and product identifiers, SDL mapping type, and whether the device is virtual.
- Report controller touchpads, gyro, accelerometer and rumble capabilities when SDL can open the device.
- Give identical controller names distinct labels and report capability-query failures per device.
- Exercise controller discovery with duplicate gamepads and an unmapped virtual joystick on test machines without a Vulkan surface.
- Preview each replay script instruction's player and scheduled frame from a standalone timeline command.
- Match runtime ordering for absolute and relative replay starts and identify clamped frame requests.
- Report earliest possible start frames for instructions whose schedules depend on a game mark or picture.
- Detect replay instructions that can never start before the explicit or scripted end.
- Check scene scripts and picture assertions against their effective end when strict schedule linting is selected.

- List default or profile-specific control bindings with canonical input names in text and JSON.
- Verify SDL keyboard names in the control inventory and distinguish unknown keys from usable inputs.
- Filter the control inventory to unbound controls and fail checks for named controls that lack a usable input.

- Inspect data profiles in a read-only command that requires neither a running game nor a folder lock.
- Report committed save integrity, format, and logical and stored sizes alongside settings status.
- Expose queued import and backup health in the profile report without consuming imports or modifying backups.
- Identify empty profiles without creating save, settings, or lock files.
- Search the Controls binding table by control labels, canonical names, and assigned keys or controller inputs.
- Filter the Controls table to unbound rows and clear both filters in one action.
- Keep a pending binding visible and suspend filter and reset actions while capturing input.

- Measure each WAV channel's RMS amplitude and average sample value.
- Locate the first and last above-threshold frames and count leading and trailing silence per WAV channel.
- Set a minimum PCM16 amplitude for signal detection and require a chosen number of active channels.
- Identify affected channels and sample values at the first differing WAV frame.
- Allow an explicit per-sample PCM16 tolerance in saved WAV and live replay comparisons.
- Check each repeat against its expected audio baseline so tolerance cannot hide drift through the first run.
- Recheck WAV header metadata after reopening both recordings for comparison.

- Validate a settings file or profile without opening the game or triggering automatic rewrites.
- Report settings format versions, newer-format compatibility, and parser diagnostics in JSON.
- Normalize readable settings to a new current-format file with atomic publication that preserves existing destinations.
- Recover valid settings into a separate normalized file while reporting entries restored to defaults.
- Compare loaded settings across different file versions while ignoring comments and equivalent syntax.
- Filter settings comparisons by section and report changed keys and values in JSON.
- Report missing picture frames independently on each side of a replay comparison.
- Count changed hashes, dimensions, and color metadata separately for frames present in both replay captures.
- Include bounded chronological per-frame difference details in text and JSON comparisons.
- Compare mismatched picture logs by merging ordered frames without building full sets of their lines.

- Identify the primary monitor and SDL video driver in structured device listings.
- Report both full and usable monitor bounds, retaining coordinates for multi-monitor layouts.
- Include per-display content scaling and both current and desktop monitor modes in JSON.
- Use precise refresh-rate fractions for monitor mode reporting and retain diagnostics when display enumeration fails.

- List distinct numbered choices for duplicate sound-device names while keeping saved unnumbered preferences compatible.
- Report the current SDL audio driver and default playback device in JSON device inventory.
- Include reported sample rate, channel count, and period size for each playback device in JSON inventory.
- Distinguish sound backend startup failures from an empty device list and return the backend error.
- Approve canonical timing CSVs alongside picture baselines with staged publication.
- Preview timing approval without writing and validate that its CSV covers all captured pictures before publication.
- Reject a timing baseline destination linked to its own source so approval cannot overwrite its input.

- Apply repeatable absolute timing budgets on each live replay run.
- Compare each live replay against the saved timing CSV for its scene, with frame coverage and timing and counter deltas in the report.
- Enforce timing and counter regression budgets independently for every repeat of a live replay.
- Preserve new captures for diagnosis when an expected timing file is missing and reject baselines that alias an output file.

- Validate every PNG screenshot chunk checksum while reading it in bounded blocks.
- Reject nonconsecutive PNG image-data chunks in replay screenshots.
- Validate compressed RGB and RGBA screenshot data, including complete streams and the declared image dimensions.
- Reject invalid scanline filters in replay screenshots produced in the runtime PNG formats.

- Add a structured course audit with missing archives, conflicting selectors, and affected course details.
- Summarize audited course counts by season and type, including unnamed seasons and unique matched archives.
- Report archive copies across StageData roots and optionally fail when a selected archive exists in multiple roots.

- Skip optional renderer texture dumps after a recoverable readback allocation failure, keeping game rendering available.
- Set repeatable absolute timing ceilings for saved captures, including peak frame time and selected percentiles.
- Check timing regressions for selected metrics and statistics against the matching baseline frames.
- Limit regressions in command submissions and synchronization counts with repeatable counter budgets.
- Report each exceeded or unavailable budget measurement in structured timing results.

- Give GPUs with identical driver names stable numbered selections while accepting previously saved GPU preferences.
- Include the automatic GPU choice and its Vulkan API version in JSON device listings.
- Stream alpha-preserving texture-dump PNGs through the shared encoder with bounded encoder buffers.
- Verify decoded texture-dump pixels and alpha on native Vulkan with synthetic textures and a Unicode output path.

- F9 screenshots can be saved in a folder selected for one launch.
- Manual screenshots publish a new file without replacing an existing capture.

- A standalone export command copies a validated committed save to a new file.
- Save exports preserve an existing destination and publish one complete copy even when exports race.

- Desktop launches can select a data folder on the command line ahead of both environment overrides.
- The hostless executable accepts the same profile argument and holds its normal lock in the selected folder.

- Manual save backups can have filename-safe labels, including Unicode text.
- The save import menu shows the player's backup labels and retains them on repeated copies.
- Backup listing resolves same-timestamp ties by numeric copy sequence.
- The machine-readable backup inventory includes each copy's label.

- Game layout JSON reports module-specific validation results and errors.
- Game layout JSON lists add-on title IDs and reports the result of each add-on folder check.
- Replay approval refuses a capture that omits any explicitly checked frame, including periodic selections.
- Replay approval evaluates the scene's picture requirements before replacing a baseline.
- Scene lint reports picture selectors that can never be reached within the configured frame range.
- A replay baseline approval can be previewed without creating or writing its destination.
- Replay baseline approval reports planned or published files and errors as JSON.

- Save comparisons can return the first differing offset and distinguish storage equality from data equality in JSON.
- The save import queue can report ready, incomplete or empty as JSON without creating the data folder.
- Backup listings can report each stored copy's file size and validation result as JSON.

- Game layout checks can produce JSON with resolved paths, shader pack metadata and all detected problems.
- Device inventories can emit JSON names and report unavailable device classes in the same format.
- Save validation can return version and size metadata as JSON.
- Replay script validation can return an instruction count or parser error as JSON.

- Timing reports record the full selected frame coverage, including gaps.
- Saved timing comparisons can enforce a p95 budget only when both captures cover the same selected frames.
- Saved timing comparisons report submission and synchronization count changes separately from durations.

- Players can override Vsync for a single launch from the command line or environment.
- The window focus pause preference can be overridden for one launch.
- The audio queue latency can be set for a single run without editing settings.
- Replay timing reports include the change between consecutive frame intervals and omit pauses and gaps.

- The game executable can start GPU profiling and write a timing CSV chosen on the command line.
- GPU profiling can be disabled for a single launch even when it is enabled in the environment.

- The save check reports the version, declared data size and stored file size.
- A standalone command compares validated save files and folders and distinguishes padding changes from changes to save data.
- Save comparisons report the first differing offset within declared save data.
- Replay screenshot checks verify the PNG header checksum and require an image-data chunk.
- Screenshot validation detects out-of-bounds PNG chunks and reports an invalid capture instead of a zero count.

- The in-game save import list includes local backups alongside emulator saves.
- Local backup choices check save data and identify damaged backups before they can be queued.
- A local backup can be queued for startup while preserving both the chosen copy and the save it replaces.

- A native integration test validates complete and truncated synthetic module layouts without game files.
- A native startup test covers invalid capture options and a blocked headless data folder.
- A headless Vulkan integration test runs a synthetic replay twice and verifies its picture hashes, screenshots and timing counters.

- The executable lists available graphics devices without opening game data.
- A standalone display inventory reports selectable monitor names without creating a game window.
- A standalone playback-device inventory prints the names accepted by the sound-device setting.

- Course archive checks can include additional StageData directories, including add-on locations.
- Course archive listings can show full paths to every matching copy.
- Repeated archive roots and identical filenames across roots do not inflate archive counts.

- Replay launch options are validated before the runtime opens the game data folder.
- A busy data folder stops a headless capture or scripted replay without opening a modal warning.
- Replay frame-selector arguments report a missing screenshot or hash destination before launch.

- Players can choose a named display or the primary display for one launch.
- The graphics device can be selected by name for one run, with automatic selection available.
- The playback device can be selected by name for one run, with the system default available.
- The settings menu identifies launch device overrides while continuing to save the player's preferences.

- Saved WAV files can be summarized without launching a replay, with duration and per-channel peak, nonzero and full-scale sample counts.
- A standalone WAV check can require a nonzero signal.
- Replay runs can require a nonzero signal, report channel levels and retain their WAVs for diagnosis.
- WAV validation rejects recordings whose data chunk ends partway through a sample frame.

- Players can set the launch window size or headless capture size with a command-line override.
- Invalid window-size arguments are reported before opening the game data folder.
- The replay runner can set one capture size across all selected scenes and repeats.

- Course listings can filter by one or more season IDs.
- Course listings can search for part of a stage name with Unicode case folding.
- Course selector checks report competing course IDs, season-stage pairs and names across the full list.

- Replay screenshot validation identifies incomplete PNG files and retains the affected capture for diagnosis.
- A frame-selected capture must have a numbered PNG with the same dimensions as its recorded picture.
- Replay JSON reports the number of screenshots published per run.
- Timing reports summarize command-buffer submissions and synchronization counts over the same selected frames.
- Timing CSV validation rejects malformed counters, missing columns in data rows and nondecimal frame identifiers.

- Renderer texture and shader diagnostic dumps support Unicode output directories.
- RGBA texture dumps publish complete PNG files while preserving a blocked destination.
- Shader trace dumps publish atomically, report write errors and track program IDs separately from stage numbers.
- Depth diagnostics show nonfinite samples in magenta and report the range of finite samples.
- A replay keeps both the named and numbered PNG when its script and frame selector request the same picture.

- The renderer resumes wall, game and flip interval measurement with a fresh baseline after a pause.
- Renderer summaries include flip timing and omit unavailable intervals from percentile and jitter calculations.
- Timing capture reports destinations that cannot be written and keeps profiling in the log.
- Replay tooling can summarize a saved timing CSV without starting the game.
- Saved timing captures can be compared with percentile deltas and a wall-time regression budget.
- Replay timing validation checks that captured pictures have timing rows even outside the summary range.
- Builds with a display and without an in-game settings menu still apply configured controllers, input thresholds and rumble strength.

- Guest save creation reserves its destination exclusively and sizes the open file before reporting success.
- Replay runs can keep the renderer timing CSV for every run and archive a canonical copy.
- Replay timing reports summarize selected frames and omit interval values that were unavailable.
- A replay can fail when its wall-time 95th percentile exceeds an explicit budget.
- Missing or malformed timing captures produce a replay failure with the row or output problem identified.

- Successful save writes are visible through other handles on the working copy before a commit.
- Explicit save flushes synchronize the working file to storage.
- A failed save write or flush prevents the working copy from replacing the last committed save.

- The command line can make a separate backup of the committed save without changing the import queue.
- The command line lists restorable backup files, newest first, and skips incomplete backup folders.

- A save file can be queued for the next launch from the command line under the game data folder lock.
- The command line can report whether a save import is queued, incomplete or empty.
- The command line can clear a queued or incomplete save import while leaving the current save in place.
- The runtime applies queued save imports before starting the guest in hostless builds.

- Players can select and queue an individual save file from the settings menu, alongside emulator saves.
- A selected save is checked before replacing a queued import, and files in the staging folder are preserved.
- The game executable can check an individual save file or save folder without starting the game.

- Players can swap movement between the left and right analogue sticks on dual-stick controllers.
- Stick response curves adjust partial movement while keeping the dead zone, direction and full travel intact.

- A game layout can name a shader pack in a custom location, with relative paths resolved from the game folder.
- Layout validation identifies a missing ExeFS folder or a file in its place.
- Automatic game discovery offers malformed layout files for diagnosis alongside incomplete game folders.
- Startup diagnoses truncated module segments before mapping the module into guest memory.

- Replay runs can capture screenshots at selected frames without adding shot commands to a scene script.
- Replay runs can compare recorded audio against an approved WAV and report the first frame that differs.
- Baseline approval can publish valid audio recordings and picture hashes together.
- A replay that requests audio but records none clears its obsolete WAV so later approval cannot use an older recording.

- Game folder checks can verify that installed ExeFS module headers match the build and that their segment ranges fit.
- Game folder checks can verify each configured add-on title and folder.
- A single game folder check reports module, add-on and shader pack problems together.
- Add-on enumeration includes only configured folders that exist.
- The runtime refuses unsupported add-on indexes even if a layout lists them.

- Course listings can show the actual archive filenames in text mode.
- Course archive checks report named stages with no matching files and return a failure status for automation.
- Archive matching assigns shared filename prefixes to the most specific course.
- Stage listings reject malformed course, season and stage IDs before selecting or displaying courses.

- Replay tools can run, inspect, validate and bless an alternate scene definition without editing the built-in suite.
- Scenes can load a separate UTF-8 script relative to their definition file and archive the script with the run.
- Scene listing and validation can emit JSON, and scene listing can select particular names.
- Replay validation catches an empty suite and picture requirements that extend past a scene's end.

- Touchscreen input now uses the game picture directly, including its placement on high-DPI and letterboxed windows.
- The first active finger owns the gesture, and brief taps remain available until the game samples them.
- New touch gestures start with a zero time delta, including when control passes from a finger to the mouse.

- Controller setup finds eligible controllers past gaps in the ports and selects an available controller.
- Reassigning controller slots or replacing the input source clears stale buttons while preserving the sample counters.
- Disconnecting or reassigning a controller stops its previous rumble, and a disconnected controller ignores rumble until it reconnects.
- Motion and vibration requests return no handles for unsupported controller styles.
- Controller state and device queries check guest buffer ranges before reading or writing data.
- Concurrent settings tests reserve private directories to keep fixtures independent across builds.

- The game can record audio to a WAV path chosen on the command line, overriding the environment for that run.

- Saved WAVs and replay output folders can be compared directly, including a JSON report of audio differences.
- Repeated replay runs keep a canonical screenshot folder and include individual screenshot paths in JSON reports.

- Replay checks can capture the final mix as a WAV for each scene and keep each recording from repeated runs.
- Replay checks report missing, empty or truncated audio captures and include valid audio details in JSON reports.
- Repeated replays compare audio samples and report the first differing audio frame even when every picture matches.

- WAV captures finalize their last samples when the window closes, a replay ends, or the guest exits.
- A recording closes when the audio output changes channel layout or sample rate, keeping the WAV in one format.
- The log reports when an audio capture cannot write or finalize its WAV file.
- Concurrent audio tracing respects the same 4,000-line limit across all threads.

- Circular stick response also applies to keyboard diagonals and mixed remapped inputs.

- Temporal upscaling uses the replay frame interval, independent of how quickly the host renders.
- Temporal upscaling clears its history after a long pause in live play.

- Frame-time samples resume after the first new picture, so time spent paused stays out of the performance overlay.

- The game can subscribe to operation and performance mode notifications independently.
- Rapid dock changes retain the newest notification when the guest's queue fills.

- The game executable can validate a replay script without starting the game or opening a window.

- Replay scripts and end frames can be selected on the command line, with command-line values taking precedence.
- Picture hash output, screenshots and their frame selectors can be configured directly on the replay command line.
- Account enumeration validates its outputs before returning the local user.
- Opening a user checks that the caller can receive the account handle.
- Reading a user ID supports an overlapping input handle and destination.
- Clock and calendar calls validate the guest's output ranges before writing.
- Add-on enumeration returns zero results when the guest supplies no output buffer.

- Save commits and guest renames share the platform's exclusive rename operation where available.
- Guest space queries report the volume's capacity and the capacity available for writes through the mount.
- Guest file opens reject unsupported modes before opening a host file.
- Guest directory opens reject unsupported flags and require an entry type.
- Individual control bindings can be restored to their positional defaults from the settings menu.
- Binding the same input again preserves its position and spelling in the control's list.

- Unmounting closes that mount's file and directory handles after outstanding reads finish, so old handles cannot reach a new working save.

- Guest directory handles report their total entries without moving the read cursor.
- Directory listings can omit file sizes when the guest only requests names and types.
- Guest file renames keep the source and destination inside the original writable mount and preserve existing destinations.
- Guest directory renames keep the directory's children and protect the mounted save root.
- The guest can delete empty save directories while preserving nonempty ones.

- PNG-only replay captures skip the picture hash unless a file or script requests it.
- Replay scheduling checks for a screenshot without copying its name on the game thread.

- Replays return a failure status when a requested picture cannot be read back.
- Failed screenshot or hash writes are reported in the replay's final exit status.
- A replay scene that cannot launch or publish its results no longer prevents independent scenes from running.

- An optional window focus setting pauses gameplay and sound while the game is in the background.
- Replay runs offer JSON reports with each scene's result, exit codes, timings and output paths.

- The POSIX launcher stops and reaps abandoned build tools when their process handles are released.
- The macOS launcher wakes when a child process exits instead of waiting for the remainder of its polling interval.

- Screenshot files are written in the background so PNG encoding and disk writes do not hold up the game window.
- NVN device capabilities use an indexed table without per-query tree lookups.
- NVN timestamp conversion saturates when the result exceeds the nanosecond counter range.

- A replacement motion controller starts a fresh sensor clock and orientation in its player's slot.
- Mouse camera input follows the same release and focus rules as the rest of gameplay input when leaving settings.

- Raising the frame queue limit releases a waiting game frame immediately.
- The display releases borrowed GPU images safely and can redraw after the renderer detaches.

- The layout check can require a readable, nonempty shader index before launching the game.

- Release, replay and benchmark publishers reject duplicate or overlapping staged outputs before replacing files.
- A failed release rollback still restores the other outputs and retains the previous files that couldn't be moved.

- Opening and closing settings without edits preserves the existing settings file.
- Quitting retries any settings edit that could not be saved earlier in the session.
- POSIX launcher faults report the signal and build directly, without waiting for the standard I/O locks.
- POSIX runtime faults write the host instruction and guest registers directly to the game log and console.
- Runtime crash reports identify the platform signal or exception code.

- The controller's analogue dead zone can be adjusted for movement, camera, motion aiming and the touch pointer.
- Circular stick response keeps diagonal travel within a circle and applies the same dead zone in every direction.

- The course listing accepts the same course ID, season-stage and name selectors as the game's start-stage option.
- The course listing can filter both text and JSON output by multiple course types.

- Sound playback clears queued samples when settings pauses the game and carries the paused state across output device changes.
- The game audio mixer stops rendering during a settings pause and resumes without treating it as an underrun.
- Concurrent manual and automatic audio renders use separate channel conversion buffers.

- Save import completion is reported even after the import dialog closes, and quitting waits for a requested queue update.
- Quitting through settings saves the current visit once.

- Opening settings parks gameplay at the next frame boundary while keeping the last picture visible under the menu.
- Resuming from settings restarts the simulation clock without catching up on time spent paused.
- Settings remains available during startup if the game has yet to reach its frame boundary.

- Replays advance past a rejected render target without recording the previous picture under a new frame number.
- Replay captures wait for the guest's scripted inputs when a rendered picture arrives before the frame notification.
- Sparse replay captures only synchronize simulation at requested frames and completion.
- Replay comparisons offer structured JSON results for automation.

- Unfocused game input suppresses both finger touches and the controller's touch pointer.
- Motion capture drops repeated, out-of-order and nonfinite readings without moving the sensor clock backward.
- A controller with motion sensors keeps control of its orientation while its readings are delayed.
- Empty vibration loops and out-of-range seeks cannot leave playback repeating a single sample.
- The motors treat all nonfinite amplitudes as silence.
- Frame pacing rechecks the steady clock after coarse waits and keeps long waits within the host timer's range.

- NVN procedure lookups use separate storage from driver outputs, so a first call cannot overwrite vertex format or state values.
- NVN procedure lookup shares its cache across threads without holding the lock through calls into the guest driver.
- Buffer bindings use the available bytes in their GPU mapping, and uniform updates stay inside their mapped destination.
- Indexed and indirect draws check that their index data and argument records fit before recording work.
- Adjacent GPU ranges backed by contiguous bytes can be read as one span.

- Hostless runs lock the same data folder as windowed runs before opening logs or save data.
- POSIX data locks verify that the opened file is regular and release the handle before retrying.

- Replay scripts accept spaces around coordinate commas in the game and the validation tool.
- Replay coordinates use locale-independent decimal parsing without building temporary coordinate lists.
- Capture selectors use a sorted range lookup after normalizing overlapping and adjacent frame ranges.

- Crash-report log tails keep complete UTF-8 characters at the start of a clipped log.
- An unreadable capture image leaves the other images and trace available in the crash report.
- The Windows profiler records child output byte for byte and drains pending output when the child closes.
- Sampling reuses a fixed stack buffer and retains the bytes read before a partial stack copy.
- The profiler honors the requested stack depth, including the caller in a two-frame sample.
- Profile reports sort tied samples consistently, and failed suspends release their thread records.

- Screenshot readback handles a staging allocation failure without ending the game.
- The UTC calendar handles dates before the Unix epoch and rejects invalid or unrepresentable dates.
- Local clock conversion returns both instants in the repeated daylight-saving hour and rejects times skipped when the clocks move forward.
- Replays report UTC calendar details consistently across host time zones.
- Docking and undocking queue operation and performance notifications together, and an empty output pointer leaves the queue alone.

- Vulkan image creation caches format limits for the current device, including unsupported combinations.
- The renderer rejects oversized images before allocation and retries if the guest replaces the texture with a valid one.
- Guest pixels are uploaded only to single-sample images that accept transfer writes.
- When the renderer retires an image, it moves the image's cached views along with it.
- CPU-visible readback checks the source image's extent and transfer capability before copying.
- F9 saves the current game picture as a PNG under the data folder, after game post-processing and before display overlays.
- Screenshots convert BGRA pixels to RGB in the correct channel order and report when a capture is unavailable.

- Virtual GPU mappings preserve unaffected parts of a range when a caller remaps or unmaps its middle.
- Mapping requests validate the entire batch before changing any ranges, and a recreated backing pool cannot inherit old mappings.
- GPU memory pools respect the address-space limit and reject sizes that would wrap their backing address.
- A mapped-pool flush marks the shared renderer texture once, including when several views alias it.

- The mouse camera can require holding the middle button, which leaves ordinary pointer movement free for touch controls.
- Command recording keeps its empty list inline and publishes only completed recordings.
- A GPU submission resolves all command handles in one pass, preserving order and repeated lists.
- The GPU work queue takes ownership of the resolved list vector, and empty lists add no renderer work.
- Graphics diagnostics aggregate counters per submission with fewer atomic updates.

- Windows keeps Unicode names intact in thread diagnostics, and Linux and Apple truncate long names at character boundaries.
- The Windows timer requests 1 ms resolution once and pairs the request with cleanup on normal teardown.
- POSIX thread startup checks stack and detach attributes before launching a worker.
- Windows releases any rounded reservation returned at a different address from the one requested.
- Guest handles wrap below the mutex wait bit and skip IDs still in use.
- A guest thread accepts a single start, even when callers start it concurrently.
- Thread priority and ideal core can be read safely while another thread updates them.
- Heap resizing is serialized, and asking for the current size leaves the memory map alone.
- The kernel allocator checks rounding and alignment before reserving space, and empty memory map updates preserve surrounding pages.
- A focus loss clears pending camera and controller input even if the window regains focus before the poll returns.

- Mutex, condition-variable and address waiters have per-address FIFO queues, so waking one address leaves other queues untouched.
- Event and thread notifications visit only their registered waiters, including handles that share the same event.
- Arbitration updates use defined 32-bit arithmetic and leave the other wait queues intact when one thread times out.
- Timed waits keep their requested deadline up to the clock's limit and honor cancellation when it arrives with the timeout.

- IPC checks command headers, descriptors and argument lengths against the caller's message buffer.
- IPC replies fit the caller's advertised capacity, including compact user buffers and the handles and padding in a domain response.
- A session enters domain mode only once the reply can be written, and the native fixture covers both TIPC and CMIF request and reply paths.

- The module loader reads raw segments directly into mapped memory and reuses scratch storage for compressed segments.
- Startup checks the module header's text and read-only section sizes against the generated build before mapping it.
- The runtime checks dispatch entries, relocation targets and reserved module ranges before using the generated tables.

- The Controls menu offers separate camera axis inversion and camera stick sensitivity, with settings that take effect during play.
- The mouse camera receives relative window motion and applies it once per logic step.
- Camera motion accumulated while the menu is opening or the window loses focus is discarded, and touch-generated mouse events stay out of camera input.
- A mouse sample with one invalid axis keeps its valid input, and camera deltas are transferred together between the host and game threads.

- Host-call thunks publish immutable entries for concurrent dispatch while other threads register new names.
- Host-call dispatch restores the caller's trace name when a handler unwinds, and existing symbol names can be looked up without allocating.
- Fault descriptions and call traces use a function-symbol index that preserves the earliest alias at each address.
- Backtraces check the full frame record before reading it, and call traces read values only from a readable range.
- Call-trace filters trim their entries and validate numeric environment options.
- Stub reporting reuses existing name keys and releases the recording lock before sorting and logging the snapshot.

- Game discovery prefers a complete layout over partial copies and accepts complete layouts with custom ExeFS and RomFS names.
- On iOS, an incomplete game folder keeps the discovery dialog open so the player can finish copying files and check again.
- Windows layout files report drive-relative paths explicitly, and settings reads share the runtime's bounded regular-file reader.

- Windows positional reads preserve the file stream's cursor while other reads share the handle.
- Positional reads validate their byte range before touching the stream and distinguish short EOF reads from errors.
- Save and content mounts reject invalid names before creating a working copy.
- Filesystem metadata queries check the result buffer, and writes validate the option range before updating a file.
- The save shutdown wait uses a timed lock instead of polling at millisecond intervals.

- Resolution selection searches the full supported scale range and can go below native size to stay within the device's image limit.
- Integer scaling falls back to a safe fractional size when no whole factor fits and reports when the requested factor was reduced.
- Display, texture-pool, scene and shadow sizes stay within their numeric ranges, including unusually large dimensions.
- Camera interpolation leaves invalid or degenerate shot transitions on the current camera instead of writing a collapsed view matrix.
- Exposure blending retains very small adaptation rates across multiple logic steps.

- The benchmark generator publishes source, image, layout and size reports together and restores the previous set after a failed replacement.
- Benchmark images zero the declared BSS range and apply relative relocations at their mapped addresses.
- Benchmark names, selections, function lists and output paths are checked before publication, and generated labels are escaped as UTF-8.
- The benchmark executable rejects invalid run arguments, mismatched image sizes and invalid function ranges before dispatch.
- Timing uses a fallback Windows thread clock where cycle counting is unavailable and tracks the fastest batch without allocating during a timed call.

- The course list reader reuses decoded shared containers and repeated strings and rejects pointers into the BYML header.
- Course archive matches are reused across repeated stage names while each output row owns its archive list.
- Course list output uses UTF-8 for redirected text and emits valid JSON or reports an error before writing it.

- Camera history uses the scene capture rendered for each view and restarts when its source or output changes.
- Camera reprojection accepts valid projections with small homogeneous scales and rejects unrepresentable matrices before passing them to the shader.
- Motion diagnostics check transfer support before reading a GPU probe and reuse at most one probe per submission.
- The temporal upscaler checks the requested output against the graphics device's image limit before allocating.

- Motion fusion integrates the full gyroscope rotation over each sample, preserving the turn when sample intervals vary.
- Small gyroscope increments use a polynomial rotation step and retain the calibrated accelerometer correction.

- Guest presents apply the console's requested interval once, keeping the flip rate in step with the vsync event rate.
- The pacing simulator exercises the same present policy as the runtime, including restarting after an unpaced interval.
- Nonpositive frame caps use the default console timing and stable rates skip redundant fraction reduction in the ticker.

- The display processes queued focus transitions in order and drops shortcut presses received while unfocused.
- The menu sees focus as it was for each input event, including when focus changes twice in a single poll.
- Touch events for another window stay out of the game window's event hook.

- The launcher accepts a UTF-8 byte-order mark in the player kit version file.
- Size-limited launcher metadata reads reject oversized files before accumulating their contents.
- Log excerpts preserve lines written with CRLF or carriage-return progress updates and avoid starting in the middle of a UTF-8 code point.
- Launcher flag expansion copies literal spans in one pass and leaves inserted text untouched.

- Repeated screenshots of the same headless frame reuse the completed Vulkan readback.
- Redrawing an uploaded frame keeps its GPU pixels and only uploads again after new CPU pixels arrive.
- Display preparation and drawing use the same calculated viewport, and large screenshot buffers are released if result allocation fails.

- The launcher checks dynamic rendering, synchronization2, graphics and compute queues, and swapchain support before starting a build.
- Launcher graphics checks retry changing Vulkan device lists, keep dispatch functions local to the probe and release the temporary instance on every result.
- Vulkan compatibility errors identify the missing requirement for each detected device.

- Host audio keeps queued samples intact when submitted stereo data is invalid or queue allocation fails.
- The adaptive audio buffer processes accumulated underruns in one update and respects its latency cap.
- Host audio normalizes invalid latency and device periods before calculating queue limits or frame counts.
- Audio telemetry samples queue counts and durations together while producers and callbacks are active.

- The lifter reuses jump-table lookups for unchanged function ranges across analysis passes.
- Jump-table decoding handles extended signed offsets and 64-bit table entries.
- A jump-table compare must guard the load, and a table with a known size must fit entirely in the module image.
- Jump-table fallback deduplicates candidate bases before reading them.

- ABI analysis propagates changed register summaries through their callers without rescanning the whole call graph.
- The lifter distinguishes a saved register from a stack store made after the register was overwritten.
- Register localization reuses call patterns, tracks pending lines compactly and emits stores for the dirty registers directly.

- The NSO statistics command validates its arguments and publishes complete UTF-8 reports without overwriting its input.
- Statistics bucket vector operands correctly and account for undecoded words and trailing bytes.
- Statistics reports sort equally frequent instructions consistently across modules.

- Unwind parsing checks table counts, record bounds and augmentation lengths before reading pointers.
- Encoded unwind integers must terminate within their frame record and fit the 64-bit module format.
- The lifter accepts version 4 unwind records with 64-bit addresses and skips repeated references to one frame entry.

- The runtime LZ4 decoder copies repeated matches in increasing blocks and uses a single fill for repeated bytes.
- LZ4 length extensions are checked against the remaining output before copying.
- The runtime NSO loader validates all segment ranges before writing and rejects overlapping output segments.
- Module decoding and audio update parsing use the shared byte-range overlap check.

- The Python NSO reader checks segment bounds and streams uncompressed data directly into the module image.
- The lifter validates compressed segment size, runtime memory placement and MOD0 data before analysis.
- Dynamic symbol reading uses the symbol count when available and checks that each name ends inside its string table.
- Overlapping NSO relocation inventories keep each physical entry once, and partial relocation or initializer entries are rejected.
- NSO files with empty unwind metadata load without treating the MOD0 header as unwind data.

- Whole-module analysis indexes branch sites once and scans those sites as function ranges change.
- Branch target promotion continues until the discovered function boundaries are complete.
- Out-of-module calls no longer seed local functions, and unwind ranges cannot extend beyond the text segment.
- Function lookup uses the sorted function list directly, and simple operand parsing avoids character-by-character scans.

- Lifter output replacement retries transient Windows sharing conflicts.
- A debug lift with an unmatched function offset preserves existing generated output.
- Launcher object caching ignores temporary files left by an interrupted lift.

- The lifter publishes changed C++ files and stamps through private sibling temporaries, preserving the previous output if a replacement fails.
- Lifting uses UTF-8 for generated files and preserves unchanged compiler coverage reports.
- Stale output cleanup handles bracketed folder names and preserves handwritten numbered C++ files.
- Lift stamps separate same-named extra inputs, skip incomplete temporary files and detect missing outputs before reading their contents.
- Lifter worker defaults follow process CPU availability and recover from malformed job overrides.
- The lift command validates addresses, module identifiers and dispatch offsets before analysis, and keeps stamps separate from both input and generated files.
- Generated C++ strings escape control bytes, and lift progress uses a monotonic clock.

- Replay motion catch-up finds the most recent matching gyro and accelerometer inputs without rereading later frames.

- Replay input sources remain valid across stop and restart and return neutral controls when stopped.
- Replay clock users can read the published frame counter and mode without taking the capture lock.
- Replay pad polls reuse unchanged state per player and refresh it when a mark or hash activates input.
- Replay keeps touch, motion and pad inputs in separate active lists, with motion history limited to the readings a poll can return.
- Replay capture skips a missing readback callback and clears stale setup errors after a successful start.

- Shared file reads check the opened file type and return promptly for directories and named pipes.
- Metadata reads reject oversized files before reading, reserve storage from the file size, and use larger transfer blocks.
- Shared file reads preserve the caller's previous bytes if allocation fails.

- Pipeline cache files load driver payloads directly from their validated input buffer.
- Pipeline cache writes stage headers and driver data together without first copying the complete payload.
- Pipeline journals compact duplicate entries while preserving the stored order and bytes of unique states.
- New pipeline records append to the journal batch without a separate allocation per record.
- Pipeline cache reads recover from allocation failure by starting with an empty cache.

- Audio buffer size queries reject invalid shapes and arithmetic overflow for aux, circular and performance buffers.
- Performance frame cursors validate entries and frame boundaries and keep the current frame when advancing fails.
- Audio renderer initialization and device enumeration handle missing destination objects.

- Automatic 32 kHz and 48 kHz audio renderers with matching frame durations can play together.
- Mixed-rate audio interpolates across frame boundaries and returns to the remaining renderer's native rate when the faster stream stops.
- Audio pacing waits for updates from renderers that can contribute to the current frame.
- The audio frame pump checks for shutdown while waiting on a hurried frame.
- Audio listener removal waits for callbacks to finish, and a second frame pump leaves the active listener in place.
- Closing an already-closed audio renderer skips the closing callback.

- Replay scheduler handoffs wake only the guest thread whose turn has arrived.
- Replay timer cancellation removes the selected timer directly and preserves the order of equal deadlines.
- Replay watchdogs report saved return addresses and read kernel wait details while holding the kernel lock.
- Replay diagnostics accept a report request for frame zero and report renewed stalls after a recovery.

- A live Display setting adjusts the settings menu and runtime overlays from 75% to 200%, alongside system display scaling.
- Settings format 3 saves menu size while older settings files keep their current preferences.
- Frame-time graphs and notice overlays adapt to narrower windows and larger menu sizes.
- Settings tabs scroll horizontally when they do not fit, and confirmation text wraps within the window.

- Linux launcher waits wake on child exit when the kernel provides process descriptors, with a polling fallback on older hosts.

- Launcher cleanup preserves old files when the release inventory is invalid or unavailable.
- Windows release inventory comparisons preserve paths with equivalent Unicode case and reject malformed UTF-8.
- Cleanup skips a subtree when enumeration fails and reports the affected path.
- Cleanup processes file and directory removals in a stable order and reports failed empty-directory removals.
- Remembered disc migration retains records with embedded NULs and accepts a readable legacy path when the destination is damaged.

- The sampler cache retires the least recently used sampler at capacity and keeps the renderer's stand-in.
- Sampler cache keys reflect effective Vulkan state, sharing equivalent settings and ignoring unused comparison and border values.
- Nonfinite sampler settings are normalized before creating a Vulkan sampler.

- The renderer opens its next command buffer when work arrives and avoids empty submissions after a present.
- Idle renderer waits respect the deadline for submitting work already recorded.
- A game thread waiting for GPU work wakes the renderer so it can flush or check fences sooner.

- Renderer timing counts each active submission slot once, including when GPU timestamps are unavailable.
- Timing keeps pending frames until their late results arrive and writes CSV rows in frame order.
- Renderer timing reports the final partial summary at shutdown.
- Timing summaries reuse one fixed buffer for percentile calculations.
- Renderer timing falls back to CPU timings when a timestamp query pool cannot be made, and clamps overflowing GPU durations.

- CPU-visible texture readbacks track the GPU image that was written through texture replacement.
- Repeated draws to one CPU-visible image queue it for readback once per GPU submission.
- Rejected texture copies preserve CPU-visible texture backing.
- Texture copies and clears outside the base mip leave its guest backing alone.
- CPU-visible readback checks the size limit before computing the byte count and copies tight pitched rows together.

- Desktop controller motion reuses polling and transfer buffers across frames.
- Controller polling drains blocked motion without constructing a batch and keeps at most the newest 200 valid readings.
- Replay motion can fill a caller-owned buffer across polls.
- Six-axis sensor bursts reuse the connection state for the batch.
- Switching input sources or re-enabling motion starts a fresh sensor clock and mouse anchor.
- Six-axis sensor timing accepts zero as the first reading's timestamp.

- Post processing grows its descriptor pools as new source views appear, keeping live source descriptors until retirement.
- Retiring a post-processing view makes its descriptor slot available to later sources.
- Post-processing output allocation waits only when replacing existing images, and one wait covers both passes.
- Post processing creates sampling descriptors only for targets that it samples.
- In-place FXAA allocates its scratch copy with only the usage flags it needs.
- Post-processing passes skip incomplete frames before issuing GPU work.

- Vibration graphs reuse their update order until a node or connection changes.
- Vibration graph ordering uses an explicit stack and preserves feedback sampling order.
- Vibration mixers and device sends reuse their buffers between updates.
- Vibration playback clears the guest playing flag at the end of a file.
- Loading missing or invalid vibration data stops the previous vibration.
- Vibration sample decoding reuses the frequency steps shared by each octave.

- Cancel interrupts active launcher recompiler, compiler and linker processes, including the compiler version probe.
- Launcher build folder scans check for cancellation while enumerating their contents.
- Launcher builds reject generated source paths that would share an object or block another object's output directory.
- A blocked object cache skips per-source fingerprinting and cache writes while compilation proceeds.
- Windows process waits return as soon as a build tool exits.

- Guest filesystem calls check directory and file buffers before address calculations and keep the directory cursor on rejected reads.
- Directory entries preserve complete UTF-8 characters and skip files too large for their signed size field.
- Guest file writes reject unknown file sizes, and empty writes skip the seek and data copy.
- Guest filesystem paths reject absent names and embedded NULs.

- Save folder moves refuse occupied destinations, including empty directories.
- Save commits detect genuine directory flush failures before publishing the staged copy.

- Remounting preserves the previous working save until the replacement directory is in place.
- A commit recovers a working save moved aside by an interrupted remount and can proceed when only a stale backup is obstructed.
- Save copies reuse one transfer buffer, detect changes to the source and open staged files exclusively.
- Save tree comparison indexes relative paths without sorting them.

- Emulator save discovery accepts spaced NAND settings and resolves relative paths beside the configuration file.
- Save discovery continues past malformed path settings and scans each configured root once.
- Empty Ryujinx save indexes skip directory scans, and repeated save IDs are discarded.
- Save labels handle dates outside the runtime clock's range without overflowing.

- Renderer texture uploads validate guest storage and decoded sizes before allocating staging buffers.
- Pitched texture uploads copy every layer and use one copy when rows are already tightly packed.
- Decoded mip chains allocate the final upload buffer once and expose only a complete result.
- Texture deswizzling walks each layer directly once every mip range has been validated.

- Texture subregion transfers copy aligned interior tiles with fixed-size operations.
- Texture subregion transfers compute slice and row addresses once and leave row and slice padding untouched.

- CPU ASTC decoding writes full blocks directly into the destination and only copies clipped edges.
- ASTC partitions reuse coefficients for the whole block.
- ASTC interpolation prepares weight coordinates and expanded colors once per block.
- ASTC bit reads stay inside the two words that make up a compressed block.

- CPU BC texture decoding writes interior blocks directly into aligned image rows and keeps edge copies bounded.
- BC texture decoding reuses block positions and output pitch calculations across each block row.

- Replay runs sharing an output folder serialize scene execution so dependent scenes read their own run's saves.

- Staged output publication serializes replacement and rollback across processes.
- Android Python tool builds serialize dependency and Capstone work in a shared output folder.
- Translator builds targeting the same release folder serialize compilation and checksum publication.

- Frame-time summaries keep only the slowest one percent in scratch storage and preserve the reported averages and lows.

- The stick pointer follows the actual presented picture, including letterboxing and per-axis window scaling.
- Mouse input and the stick pointer share the same recorded picture rectangle.

- The performance overlay updates its numerical summary eight times per second while keeping the frame-time plot live.

- The host reuses the current monitor refresh rate between device events and periodically checks for missed changes.

- Host controller selection finds the active remote and motion source in one pass without temporary allocations.
- Controller activity timestamps stay valid near their upper limit.
- A malformed accelerometer sample no longer poisons the remote's reference position.
- Combined controller polling reuses the strength of the strongest stick while checking the other devices.

- Blessing replay baselines publishes the selected scenes together and restores the previous files on failure.
- Replay hash logs already ordered by frame skip the duplicate index and sort. Color counts compare by their numeric value.

- Replay checks run against private data folders and publish the save, script, log, hashes and screenshots together.
- Repeated replay checks publish their canonical log, hashes and save as one set.
- Replay checks handle very large timeouts in platform-safe intervals and reject scene names reserved as Windows devices.

- The settings menu updates restart notices only when an edit changes the effective configuration.
- Changing only the language or speaker count no longer reapplies live settings before restart.
- Repeated window dimensions and device image limits no longer trigger redundant engine updates.
- Window focus changes update audio volume only when mute-on-focus-loss is enabled.

- Display and Sound enumerate devices when their picker opens and refresh after device changes.
- Binding capture only reads focused input and restores navigation when the newly assigned controller button is released.
- Long lists of assigned inputs wrap within the Controls table.

- Controller remapping checks held gamepad buttons directly and reads each bound keyboard code once per poll.
- Controller remapping shares the resolved lookup for keys assigned to several actions and skips unavailable keyboard entries.

- Pipeline prebuild skips worker creation for an empty queue and caps workers at the number of jobs.
- Shader prebuild reserves index storage, skips absent stages and checks manifest entries supplied in memory.
- Pipeline prebuild computes each program's input and output shape once and publishes its fallback table after planning.
- Pipeline prebuild counts successful pipeline creation. A compute job already being compiled does not count as a skipped dispatch.

- Single replay screenshots stream their PNG into the staged file without an image-sized output buffer.
- Streamed PNGs group file writes into 64 KiB blocks.

- Screenshot encoding computes PNG chunk checksums eight bytes at a time and produces the same file bytes.

- Linux and macOS launcher commands validate the executable and working folder before opening existing logs.
- The POSIX launcher opens both output logs before clearing either, rejects special files and uses a shared offset for aliased logs.
- POSIX launcher child startup reports descriptor, directory and process-group setup errors.
- Repeated environment overrides now use the final value on Linux and macOS, matching Windows.

- Launcher updates and startup cleanup take the same filesystem lock across launcher processes.
- Startup cleanup recognizes the generated update folder names and leaves neighboring folders with similar names alone.
- Downloaded update archives are kept apart from the unpacking folders and recovery notes.

- Controller and six-axis polling keep the newest samples in fixed-capacity buffers without per-poll history allocation.
- Controller history records the mapping active when each sample was taken and maps each input once.
- Supported controller IDs use a bounded slot mask, including lists containing only unrecognized IDs.
- Disconnecting the first controller clears its cached button state immediately.

- Disabling rumble, replacing the pad source or resetting the controller stops motors immediately.
- Invalid motor amplitudes are clamped independently on each side.
- The stick pointer ignores invalid axes and clears its transient input when controls or display modes change.
- The touch screen starts a fresh gesture when control moves between a finger, stick pointer and mouse.
- Nonfinite touch coordinates are ignored, and mouse gyro reanchors after losing focus or switching input.

- Android builds check release and self-test APK alignment before replacing either output.
- Android APK publication replaces the pair together and restores the previous files if either rename fails.
- Android build versions use decimal numbering for leading zeroes and reject malformed or out-of-range release numbers.
- The APK build reports missing SDK verification tools and device compiler configuration before starting compilation.

- The Android Python builder publishes the launcher, extensions and Capstone library together after compilation.
- Failed native Android Python builds preserve the previous tools and mark the command as failed.
- The Capstone compiler cache distinguishes the ARM64 and x86-64 targets.

- Android packaging and both build tools share the pinned NDK revision and toolchain checks.
- The Android Python build validates its compiler and CMake toolchain before downloading dependencies.
- Android dependency downloads use separate temporary files and retry a damaged cached archive in the same run.

- Translator packages stage every selected platform and its licenses before replacing an earlier release.
- The translator publisher restores the previous packages if publication fails and keeps recovery files if rollback is blocked.
- Translator checksums include the already-published platforms when only a subset is rebuilt.
- Translator publishing skips repeated platform requests and reports missing Android NDK files.

- Refresh matching, VSync and variable-refresh changes reselect the display mode while fullscreen.
- Rejected exclusive fullscreen modes fall back to borderless mode when available.
- Fullscreen and monitor-move failures appear in the Display settings and the log.
- Moving a fullscreen window waits for the necessary state changes and avoids toggling fullscreen when the selected display is already active.

- Shader packs read their index in batches and skip sorting record ranges when they already follow file order.
- Shader pack lookups parse records outside the shared file lock and reuse a single result across concurrent callers.
- Shader packs remember malformed records and reserve binding storage from checked counts.

- The alpha-test shader generator uses the same output checks and can verify its include without overwriting it.

- Shader generators validate SPIR-V output before publishing includes and can run an optional validator.
- GPU shader includes are published after compilation completes, and unchanged includes keep their timestamps.
- The GPU and post-processing shader generators support checking generated files without rewriting them.
- Shader compile failures report compiler output, and the post-processing generator detects conflicting array names.

- New audio voices start from the queue slot named by the client.
- Audio pitch conversion clamps before fixed-point rounding, and forever-looping or frequently flushed voices keep bounded counters.
- Appending a wave with a negative sample start treats it as empty.
- Aux setup checks ring alignment, capacity and separation before touching the supplied buffers.
- Aux readers and writers keep ring access bounded when counters are inconsistent.
- Sink setup checks its config, pointers and mix before claiming a slot.
- Circular sink readback calculates availability without wrapping a 32-bit intermediate.

- Circular audio sinks validate every channel before writing a sample.
- Device and circular outputs clip large finite samples to PCM16 and turn nonfinite values into silence.

- An invalid audio renderer update leaves the playing voices, mixes and other state intact.
- Audio updates reject overlapping output buffers before writing a response.
- Audio mixing reuses the submix order until the routing changes, with each depth calculated once.
- The audio pump reuses the list of effects for each mix instead of scanning and sorting effects on every frame.

- Each settings row shows the option or environment value that set it for this run.

- The Windows sampler can look for short-lived threads more often through `--thread-refresh-ms` without refreshing modules at the same rate.

- Settings parse mixed line endings without copying the entire UTF-8 file into a second stream.
- Numeric settings and command-line volume share a check for complete decimal values.
- Invalid programmatic display settings fall back to the normal frame rate, aspect and effect choices.
- Saving settings keeps device names on one line and serializes only supported language codes.

- The Windows sampler tracks reused thread IDs and closes handles as threads finish.
- CPU totals exclude threads outside the sampling window and include process startup when sampling begins at launch.
- The sampler grows its module list and filename buffer as needed, keeping module names intact for symbol lookup.
- Long sampling sessions keep native-sized offsets into recorded stack frames.

- The Windows sampler limits handle inheritance to the child's own input and output, and finishes even if a descendant keeps the sampled output pipe open.
- Stack snapshots and their reads stay within the copied stack buffer when the stack begins partway through a page.

- The Windows sampler validates numeric options, reports missing values and offers a help command.
- The Windows sampler supports Unicode command arguments and report paths.
- A sampling stop marker still leaves the configured child time limit active.
- The sampler reports failed output writes and rejects output files that refer to the same destination.
- A failed child launch leaves the previous sampler log intact.

- Crash reports skip malformed capture names, including tick values that overflow.
- Crash reports retain the interrupted capture directory when it has the same capture name as a TAR, and break timestamp ties by the capture's process.
- Crash reports identify logs included as one-MiB excerpts.

- The game executable has a `--check-layout` command that checks the extracted folder structure and reports the shader pack before starting the runtime.
- The game executable reports its build through `--version` without reserving guest memory.
- The command line accepts `--channels <2|6>` and lists it alongside the stereo and surround switches.

- Automatic language selection distinguishes locale regions from extension values and private-use tags.
- Explicit Simplified or Traditional Chinese script choices take precedence over a locale's territory.
- An explicit POSIX C language setting takes precedence over lower-priority environment values.

- Log rotation preserves the current and previous reports if a replacement fails.
- A startup with no current log retains the older report, and a newly created log cannot truncate a file that appears during startup.
- A runtime log write failure is reported once, with remaining diagnostics sent to the console.

- NVN command-memory accounting clamps at the available bytes without wrapping.
- NVN command-handle statistics count live commands without scanning every list.
- NVN queue submissions and command-list calls skip missing arrays and nonpositive counts.
- Invalid NVN presents no longer advance frame pacing or make replay capture wait for a frame that cannot arrive.
- An NVN window with no textures keeps zero active textures when the requested count changes.

- Headless captures reuse a GPU readback buffer for common frame sizes to avoid allocating it on every capture.
- Sized frame uploads reject incomplete pixel buffers and preserve the previous picture.
- Headless displays report invalid frame dimensions before creating the image.
- The display bounds CRT and FSR strengths before passing them to the shaders, using defaults for NaN input.

- Frame caps use the display driver's exact refresh fraction, including 60000/1001 Hz.
- Losing a monitor's refresh information clears the previous monitor's pacing rate.
- Fullscreen mode selection ranks and reports the refresh rates supplied as fractions.

- iOS game discovery reports a Documents folder read failure instead of treating it as an empty folder.
- iOS game discovery counts a folder and its filesystem alias once.

- The save importer validates the copied save before publishing it, including saves already in the queue at startup.
- A damaged replacement in the import queue falls back to the previous complete import when available.
- The Console page can clear an incomplete import and discard any unfinished staging copy.
- The save browser defaults to a usable result when available and shows the selected save's source folder.

- The launcher's JSON reader parses exactly representable integers without a per-number stream and preserves negative zero.
- The launcher copies unescaped ASCII JSON strings in spans while retaining UTF-8 checks.
- Launcher kit files accept mixed line endings and skip records containing an embedded NUL.

- Pipeline manifests require complete draw indices, including when a numeric prefix would reference an existing state.
- Pipeline manifests accept a UTF-8 BOM, surrounding whitespace and mixed newline styles.
- Manifest blend and vertex attributes parse into their own arrays before assignment.
- Pipeline manifest input and output accept Unicode paths from options and the environment.
- Recording skips replacement if an existing pipeline manifest cannot be read.

- Pipeline saves restore a deleted journal with its header and previously recorded states on the next batch.
- Pipeline cache loads skip duplicate compute records, and saving skips encoding duplicate states.
- A fresh journal decode replaces any previous output. Nonregular cache input paths are skipped.
- Pipeline cache statistics count bytes from successful saves, and a cache rejected by the graphics driver is marked for replacement.
- Pipeline cache folders accept UTF-8 names and keep their original location across working-directory changes.

- The monitor selector preserves literal display names when adding suffixes to repeated names.
- Unnamed monitors stay selectable with a fallback display label.

- Renderer suballocations reject unsupported alignments, and alignment padding cannot wrap past the end of a block.
- Releasing an out-of-bounds or overlapping renderer suballocation leaves the free list and allocation counts intact.
- The area downscaler calculates its footprint without overflowing at large input dimensions.

- The help command can run before the runtime reserves guest memory or configures platform timers.
- Value-bearing forms of the trace and headless flags give a diagnostic in the settings parser.

- Older builds preserve settings files written by newer versions, including files containing unfamiliar values.
- A missing `--game` folder is reported without consuming the following option. Help lists both `auto` and `window` for the window aspect.
- Layout reads leave the previous game paths intact on failure. A successful reload drops add-ons absent from the new layout.
- A directory in place of `layout.txt` gets a file-type error. Unreadable ExeFS and RomFS paths get filesystem diagnostics.
- Atomic writes report directory destinations and cyclic file links. Relative file links resolve through their parent directories before replacement.
- Interrupted filesystem sync calls are retried. Save commits flush nested directories before their parents.
- Frame pacing re-anchors after unlocked frames and when switching between replay and wall-clock time.
- Disabled tickers stay at their origin. Reducing a large rate fraction uses wide arithmetic before rounding.
- The frame-time graph copies its history in contiguous spans, including when the ring wraps.
- Continuous audio blocks pass through the transition filter directly. Fully muted and silent blocks are cleared in bulk.
- Audio buffer recovery counts quiet time from the first underrun, including at the clock origin.
- Concurrent device opens use their own latency settings when SDL's temporary period hint is set.
- An invalid WAV format leaves an active recording open.
- Capture replacement rejects an obstructed destination before it calls the encoder. A failed encoder preserves the last complete file.
- Replay scenes run in prerequisite order. A failed prerequisite skips its dependents, and an interrupted run stops its child process.
- Replay outputs cannot overlap the starting save or serve as their own expected baseline.
- Replay comparisons sort by frame number, identify the earliest missing frame and reject malformed, duplicate or empty captures.
- Replay requirements count frames with captured pictures. Blessing a baseline requires hashes for the selected scenes.
- Scene validation covers malformed fields, duplicate JSON keys, output-name collisions and reserved environment variables.
- Replay scripts use the same whitespace and axis limits in the checker and runtime. Controller connections use a separate timeline for each player.
- The staged content check reads the Git index even if the working copy has changed or disappeared. It can run from a subfolder.
- The content check reads text with UTF-8 or UTF-16 byte-order marks and scans large artifacts in chunks.
- Relative save folders stay anchored to their startup location. Hostless builds report a data folder they cannot create.
- Faulty stick and motion samples produce neutral input or preserve the last good orientation.
- Vibration files reject partial samples. A failed load clears the old player state, and disabling a loop lets playback resume from the first sample after its pause.
- Little-endian builds write PCM samples directly when recording WAV audio.
- Benchmark reporting handles invalid timings and checks subprocess output before using it. An optional timeout limits each subprocess.
- Recipe timing announces remaining work before running a function, so the wrapper can continue after a child stops.
- The Windows pacing fallback rounds short waits up and checks whether the timer actually fired.
- The launcher and runtime agree on quoted layout paths, add-on title IDs and repeated add-on entries.
- The replay clock remains monotonic at its maximum value. A capture that fails to start leaves the current replay active.
- Replay capture rejects incomplete pixel buffers, invalid screenshot names and file paths with embedded NUL bytes.
- Windows replay paths can contain characters outside the system code page. Folder comparisons report missing scenes.
- Audio pump starts and stops are serialized. An invalid guest clock reading lets the pump fall back to host timing.
- Guest replay deadlines stay in range, and waking a thread during a vsync hand-off leaves the next turn with the outer scheduler.
- The shell check tries alternate interpreters after a failed probe and reports how many scripts it actually parsed.
- Android packaging checks the NDK revision exactly, ignores unrelated prebuilt entries and bundles only the Python library and explicitly selected dependencies.
- Archive packagers reject missing parent folders and directory destinations before starting a build. License collection follows the configured dependency checkouts.
- The course listing tool reports malformed BYML references and counts actual stage archive files.
- Relative game paths stay anchored to the selected folder, and pipeline caches resolve their destination before staging a write.
- Replay color counts skip repeated adjacent pixels and grow their working storage with the observed colors.
- Save discovery checks file types, reads only actual file contents up to its limits and preserves Unicode profile names in labels.
- Ryujinx discovery uses a healthy working copy when the committed save is damaged. A damaged indexed save stays visible if neither copy passes validation.
- An out-of-range choice at first startup leaves the save import offer available on the next launch.
- Pipeline caches reject nonregular destinations and use the shared file durability routines, including full sync on Apple platforms.
- A save that fails validation after discovery leaves the current save and any queued import intact.
- Picture sizing handles nonfinite window measurements and retains precision for large drawable dimensions.
- Package scripts reject archive arguments ending in a directory separator before starting a build.
- PNG callers can supply a sized pixel buffer. Invalid paths and incomplete headers leave the existing image intact, and tightly packed decoded rows copy as a single block.
- Capture archives refuse duplicate files and paths that use a file as a directory.
- An audio removal notification received while adopting a replacement stream stays pending for recovery.
- Audio callback requests that overflow SDL's buffer size or exhaust memory enter stream recovery.
- Replay waits index matching pictures by value and discard unrelated pictures as they arrive.
- Replay waits retain only marks named by unresolved script lines and support repeated marks at the same frame.
- Replay inputs with known future start times enter the active list only when their frame arrives.
- Replay script decimals use the same grammar under different process locales.
- Replay scripts recognize CRLF, LF and CR line endings and reject nonregular files before opening them.
- Replay logs, scripts, hashes and baselines publish through sibling staging files, preserving earlier results when a write fails.
- Baseline updates detect directory destinations before publishing any selected scene.
- The replay checker reads hash logs incrementally and keeps comparing other scenes when one baseline is malformed.
- Replay frame selectors merge adjacent ranges and remove redundant intervals. The checker looks up ranges by binary search.
- Startup detects a directory or link in place of the data-folder lock and reports the obstructed path.
- Course listing reports invalid BYML string tables and duplicate map keys instead of silently interpreting them.
- The course listing tool copies only the relevant archive member and looks up stage archives by sorted filename prefixes.
- Android packaging detects missing Python modules and unreadable standard-library directories before passing an incomplete kit to the device.
- Android packaging checks the output directory again before publishing the completed project.
- Replay motion batches reserve the requested readings once and keep timestamps monotonic at the counter limit.
- The default replay color count uses a fixed-size buffer. Higher limits use a hash set to avoid shifting long color lists.
- Multiple screenshots of a replay frame reuse its encoded PNG and skip identical filenames after a successful write.
- Replay screenshot folders stay anchored to their startup location, and hash logs reject nonregular file destinations.
- Partial texture copies accept sized linear buffers and reject short or overlapping buffers before copying.
- Three-dimensional texture copies support slices without padding after the last row.
- Whole-texture copies reject overlapping mip and array-layer layouts before modifying the destination.
- NVN texture copies validate strided rows and the last pitch-linear row before writing, and only successful writes invalidate the cached texture.
- GPU timing CSV paths preserve Unicode Windows filenames.
- Closing the renderer writes its final presented frames to the timing CSV, including replays too short to fill the timing window.
- GPU wall-time recording handles an initial timestamp of zero and clock readings that move backwards.
- Renderer fence polling reports graphics-driver errors as soon as they occur.
- Control bindings recognize differently capitalized names for the same key when removing duplicates or moving a key in the menu.
- Keyboard bindings reject embedded control characters and list every reserved key in the error message.
- Settings repair skips occupied backup names, anchors backups to their original directory, and retries interrupted file syncs.
- Settings parsing reports malformed UTF-16 and retains recoverable settings with a backup of the original bytes.
- Direct settings parsing marks future formats read-only and accepts format versions that fit the version counter.
- WAV capture keeps recording if another destination cannot be opened and ignores empty PCM pointers.
- Frame-pacing deadlines saturate at the counter limit while keeping representable fractional periods exact.
- The stepper measures time relative to its wall-clock anchor and keeps exact fractional ticks through large fast-forward intervals.
- Data-folder migration rejects overlapping source and destination folders before creating staging files.
- Migration handles failures creating or listing the staging parent without throwing out of startup.
- The audio pump takes its frame format from an active automatic renderer and leaves guest-paced time available while no renderer is running.
- Concurrent audio hurry pulses cannot shorten an already scheduled pulse.
- Guest-paced audio keeps the same time budget when playback switches between 32 and 48 kHz.
- The staged content check inspects Git blobs in bounded batches and checks identical contents once.
- The staged content check keeps Git's case-sensitive paths and reads the actual staged blobs.
- Windows package checks require both lz4 modules and the FidelityFX FSR 3 license, and report unexpected files outside the download folder.
- Linux package checks include hidden top-level entries when validating the download layout.
- Linux and macOS package checks require the bundled FidelityFX FSR 3 license.
- macOS and iOS package checks validate argument paths before mounting images or invoking Xcode.
- The kit's Python installer rejects folder names that point outside the kit.
- The kit's Python installer stages the interpreter, modules and licenses before replacing its existing files.
- The Python installer retains the previous folder until publication succeeds and reports its location if restoration fails.
- Both layout readers use the same bounded parser and recognize LF, CRLF and CR line endings.
- The player kit rejects nonregular layout inputs before opening them.
- Shader pack lookup finds the same sibling file when the ExeFS path ends in a dot component.
- The Console settings page lets players find an emulator save and queue it for the next launch.
- Players can cancel a queued save import from the settings page and see cleanup failures.
- Save discovery and staging run off the settings thread so the menu stays responsive.
- First startup offers only validated, confirmed emulator saves and respects an explicit import choice in windowed mode.
- Dismissing the save-import dialog leaves the offer available at the next startup.
- Save initialization stops when recovery is blocked so it cannot replace a recoverable save with an empty one.
- Guest directory listings use a stable order and reject negative entry limits.
- Guest file size and flush calls propagate filesystem errors instead of reporting success.
- Guest file resizing acts on the open file through a rename, and capture archives reuse the same truncate helper for rollback.
- Guest file reads copy through a host buffer so texturing memory watches see updates. Positional read errors are reported and interrupted reads are retried.
- Guest file opens use native filesystem paths and close their descriptors across process restarts.

## [0.3.1] - 2026-12-18

- Tests: `qilin_padtest` runs on SDL's offscreen video driver by default, so a plain `ctest` on a desktop shows no window and takes no focus (skipped, exit 77, where Vulkan has no `VK_EXT_headless_surface`, as with most Windows drivers); a real window only with `QILIN_WINDOW_TESTS=1` or `QILIN_REQUIRE_GRAPHICS`, which CI's Test steps set.
- Scripts: the packaging scripts clear `CDPATH`, so with it set a relative `cd` no longer goes to a folder of that name elsewhere or prints the folder into a path (`$(cd ... && pwd)` held it twice); a new test, `toad_shell_syntax_test`, parses every shell script with sh and bash (bash alone for bash scripts)
- Game files: `qilin identify` and the extraction leave out an add-on content pack whose key isn't in `prod.keys`/`title.keys` (saying so) instead of failing on it, and an unreadable extra NSP in the folder (a half-downloaded copy) no longer stops the game being found. A hand-written `layout.txt` may have a UTF-8 byte order mark, Windows line ends, spaces around `=`, quoted paths and paths relative to the game folder. An extraction is redone when `romfs`, `exefs/main`, `exefs/sdk`, an add-on's folder or `layout.txt` went missing, instead of being skipped as done.
- Keys: `--keys <folder>` is the only place looked in when given (a `prod.keys` elsewhere was used quietly), `title.keys` is found in a `keys` folder beside `prod.keys`, and key files saved with a byte order mark are read.
- NSP reading (`tools/switch/nsp.py`): an XCI, NSZ, cut or damaged file is named as such in one line instead of a Python traceback; tickets with RSA-4096 or ECDSA signatures are read; personalized (console-bound) tickets are skipped as such.
- `build_shader_cache.py`: a run that stops part way (a full drive, Ctrl+C) is redone next time instead of taken as done; dotnet or git missing, a download failing and the shader pack held open by the running game are each said in one line; the player's `PYTHONPATH`/`PYTHONHOME` no longer break it.
- `stage_list.py` and `game_textures.py` work again (they called the SARC reader with the old arguments and stopped at once); a damaged archive is named and skipped.
- The settings file: a section header missing its `]` (`[sound`) no longer moves the settings under it into the wrong section; the command line takes `--fps=144` as well as `--fps 144`, and names a mistyped option (`--fulscreen`) instead of ignoring it.
- `captaintoad --help` prints the options; `--game=<folder>` works; a `TOAD_WINDOW` that isn't a size from 64x64 to 16384x16384 (`-1x-1` read as 4294967295 pixels, `10x10`) is said in the log and left out.
- Settings menu: the display and sound pages fill in their lists when opened; the window no longer leaves and re-enters full screen when another setting is applied.
- Sound: with the game set to 5.1 and a device the system opened as stereo or mono, the centre, LFE and rear channels are folded into the output instead of lost (or the output played garbled).
- Rumble: a controller the game stops using (reassigned, or rumble turned off) is stopped too, instead of rumbling until the game's next effect on it.
- Saves found in an emulator's folder: the question is asked when nothing answers it in `TOAD_IMPORT_SAVE`; a run that couldn't show the question (headless, no display) no longer records "don't import" for good.
- Saves: a save file whose last write failed (a full drive) is no longer committed over the good save.
- A crash in the game is reported (with its backtrace in `captaintoad.log`) also when the crash is a stack overflow, which used to end the game with nothing logged.
- Waits with the longest timeout (as games give "wait forever") no longer time out at once; a debug "break" the game sends only as a notification no longer stops the game.
- `--language auto` and Auto in the settings menu mean the computer's language also when `TOAD_LANGUAGE` is set.
- The shader pack is also found in the game folder when `layout.txt` names an `exefs` elsewhere (the README's place for it).
- A second copy of the game started on the same data folder (Play pressed twice) says so and stops, instead of overwriting the first's save copy and emptying its log.
- `captaintoad.log`: a log file that can't be written is said on the console.
- Graphics: shaders with clip or cull distances, dual-source blending and cube-map arrays get the device features they need (they were invalid on strict drivers); copies between integer and float textures, and of multisampled depth, are no longer sent to Vulkan as invalid blits or resolves; a sampler with mipmapping off and a minimum LOD above 0.25 is no longer invalid; with FSR 3 frame generation, resizing the window no longer leaves the present filter sampling a freed image.
- Fonts: a file in the `fonts` folder that isn't a font is named in `captaintoad.log`; on Windows, Korean text uses Malgun Gothic (it was empty boxes with Arial). The README lists the `fonts` folder.
- `TOAD_FSR3` takes any case (`Quality`) and says when its value isn't a mode, and `TOAD_FSR3_FRAME_GENERATION` other than 0 or 1 is said instead of turning frame generation off.
- Rumble: a controller no longer keeps rumbling when the game destroys or re-points the vibration target that was driving it (a scene change during an effect).
- Touch screens: a finger put down on the black bars beside the picture is no longer a touch at the picture's edge (as the mouse already did).
- `TOAD_AUDIO_CAPTURE`: when the output's format changes mid-run the capture's end is said in the log.
- The shader step no longer stops on Windows over a RomFS or archive name outside the system's code page (its job table is written as UTF-8), and a stalled download of the translator's source ends after a minute with a message.
- `qilin` (the kit's tool) on Windows reads `QILIN_PYTHON` with non-ASCII paths, and says when a step crashed (a Windows status such as a stack overflow) instead of a meaningless exit code.
- Launcher: brought up to the family's current launcher (it was the copy of two fixes ago). An update installs in a folder whose name has characters outside Windows' ANSI code page (a Cyrillic or Japanese user name); a game being replaced is put back if Windows moves it aside and then can't put the new one in place (an antivirus holding it); on Linux and macOS a download whose connection stalls ends after a minute instead of waiting for ever, and a program that can't be started leaves the last run's logs as they were; what couldn't be tidied away at the start or removed after an update is said in `tidy.log` and `update-cleanup.log`; crash reports take the newest F9 capture of the same second; a server other than GitHub turning a request away is no longer called GitHub's rate limit; the update's cleanup can no longer crash the launcher as it closes.
- The settings file: one saved as UTF-16 (Notepad's "Unicode") or with old Mac line ends (a lone CR) is read instead of every line failing and the defaults replacing it; `true`/`false` settings also take `on`/`off`, `yes`/`no` and `1`/`0` in any case; a `captaintoad.ini` that is a symbolic link is written where it points instead of being replaced by a file; the backup of a damaged file is retried while an antivirus holds it.
- On/off environment variables (`TOAD_HANDHELD`, `TOAD_INTERPOLATE`, `TOAD_AUDIO_TRACE`, `TOAD_RENDER_STATS`, `TOAD_NVN_STATS`, `TOAD_STUB_REPORT`, `TOAD_TRACE`, `TOAD_HEADLESS`, `TOAD_INPUT_LOG`, `TOAD_GPU_TIMING`, the `TOAD_PIPELINE_*` switches ...) take `1`/`on`/`true`/`yes` and `0`/`off`/`false`/`no` alike, in any case: `TOAD_AUDIO_TRACE=false` or `TOAD_INPUT_LOG=0` no longer turns the trace on, and `TOAD_HANDHELD=on` is no longer refused.
- The internal resolution is kept to frame buffers the graphics card can make (its largest image side): 400% on a phone's 2400x1080 screen asked for an image 9600 pixels wide of a card that makes 8192.
- Reading a save file at a negative offset or past its end gives the game the console's "out of range" result instead of reading nothing successfully.
- A run with no window (`TOAD_HEADLESS`, a replay's checks) no longer plays its sound on the computer's speakers (`SDL_AUDIO_DRIVER` still chooses).
- The log's settings lines no longer say `settings: settings:`; the stub report no longer lists the play-report service, parental control's initialisation or the add-on content session, which need nothing more.
- Docs: the README has `--aspect window`, `TOAD_HANDHELD`'s values; `docs/testing.md` says how on/off variables read and has `TOAD_CALL_TRACE`, `TOAD_REPLAY_THREAD_REPORT`, `TOAD_RENDER_TRACE` and `TOAD_RENDER_NO_CULL`.
- Settings menu: the Graphics device chosen is used from the next start (nothing passed it on: every start took the best-scored card); the Internal resolution list shows sizes from the window's picture (on a 1440p monitor 100% read 1920x1080); every mistake found in the settings file is shown, not only the last; binding a control while a button without a name is held takes the other button pressed.
- "Mute when in the background" also mutes a game that starts without the focus (the player clicked elsewhere during the start), instead of only after the window had gained and lost it once.
- Frame pacing follows the display's refresh when it changes (the window dragged to a monitor of another rate, full screen at another rate), not only when a setting changes.
- Controllers: one another program holds for itself is reported once, not every second; the data folder is found from `USERPROFILE` when `LOCALAPPDATA` is unset; on Linux a relative `XDG_DATA_HOME` is ignored, as the spec says, instead of putting the saves under the folder the game was started from; a `.lock` still being deleted by another program (an antivirus) counts as busy, so two copies can't run unlocked.
- Sound: the settings menu's list of devices and the sound thread reopening its output no longer race on SDL's audio start/stop count.
- Emulation: memory queries outside the address space answer as the console does (inaccessible, to the top) instead of a free region of size 0; shared memory mapped smaller than itself is refused instead of written past; an NVN memory pool initialized again without its finalize no longer leaves a freed pool in the GPU address map; fewer active window textures keep the next acquire among them.

- Build: `trim-toolchain.sh` takes the newest of several `lib/clang/<version>` folders with the Windows builtins instead of failing; CI compiles the player kit's and the benchmarks' Python scripts too.

## [0.3.0] - 2026-12-17

- Tests no longer fail only because other builds are loading the computer: toad_lifter_opt_test and toad_cpu_semantics_test keep zig's C++ library in a cache shared between runs instead of rebuilding it every run (past 300 s under load), with a 1200 s limit from measured times (up to 375 s and 231 s with every core busy); toad_audio_pump times its 20 paced frames on the test's clock and waits for the pump thread's five frames (up to 30 s) instead of a fixed 60 ms.
- **The first build is faster** (the launcher lifts and compiles the game on the player's PC):
  - The launcher now runs as many compilers as the PC has cores. Each compile asks for 600 MB (`compile_memory_mb`), not 2500. A lifted file's compiler peaks at about 150 MB, and `table.cpp`'s at 330 MB. With 2500, a 16-thread PC with 10 GB free compiled 4 files at a time.
  - The lifter writes its files on up to 8 processes (fewer when memory is short; `QILIN_LIFT_JOBS` sets the number). The output is byte for byte the same.
  - A rebuild with the same lifter and game skips the lift (`<game folder>/lift-main.stamp`, `lift-sdk.stamp`). After an update that leaves the lifter alone, every file then comes from the object cache.
  - The lifter now removes `code_NNN.cpp` files an earlier lifter wrote but this one didn't. The launcher never clears `gen/`, so they would have been compiled and linked again.
  - `nx/simd.h` includes only the SSE2/SSSE3 headers it uses, and reaches FMA through its builtin, instead of `<immintrin.h>`. Under the kit's `-march=native` that header was half a second of every lifted file's compile. The objects are the same as before.
- **The saves go where the launcher's data folder is** (`QILIN_SAVE_DIR`): with the launcher's save folder moved (its `QILIN_SAVE_DIR`), its own state and the build went there but Captain Toad still wrote its saves, settings and log to `%LOCALAPPDATA%\qilin\...`, as it read only `TOAD_SAVE_DIR`. The game now takes `TOAD_SAVE_DIR` if set, else `QILIN_SAVE_DIR` (the folder the launcher passes), else the per-user folder, as Punch-Out!!, Mario Kart: Double Dash!! and Billy Hatcher do. The pipeline cache follows it too. `qilin_paths_launcher_test` checks the folder `QILIN_SAVE_DIR` names is the one used, and that `TOAD_SAVE_DIR` wins over it.
- `qilin identify` says what was chosen when it isn't the game: one NSP file rather than its folder, an XCI cartridge image (not read: NSP files are), and another title's NSP files by title ID and version. The README's new "Your game files" section says which release works (1.3.0 with the base game), what to choose and what the check says.
- Android: after each rotation, resize or return to the app the swapchain is no longer rebuilt three more times (each with a wait for the GPU, a visible hitch): with the identity pre-transform Android calls every frame suboptimal, which is what is wanted.
- A sound device chosen in the settings and then unplugged (a USB or Bluetooth headset) no longer leaves the game silent for the rest of the session: SDL keeps such a device's stream running on a stand-in that throws the sound away, so it never looked stopped; the game now hears SDL's "device removed" and moves to the system's default (and back when it returns).
- Settings menu: changes made in it are kept when the game is left with the menu still open (the window closed, or the menu's Quit). They were saved only when the menu was closed, so that visit's changes were lost.
- Settings menu: a settings file that can't be written (a full disk, the file held by a sync client or a virus scanner) is said on screen, not only on a console the launcher doesn't show, so the player knows the changes last only until the game closes.
- Windows: the game's short sleeps (a millisecond, in the loops that wait for a load or another thread) no longer last a whole tick of Windows' timer (about 15.6 ms): they use a high-resolution timer, as the frame pacing already did. 20 sleeps of 1 ms took 300 ms before and 30 ms after.
- Textures the game clamps after one mirror (the Switch's mirror-clamp wrap modes) are drawn once, as on the console, instead of mirrored over and over, on every graphics card with Vulkan 1.2's mirror-clamp-to-edge (nearly all).
- Saves are safer: a save written to a full disk is reported to the game as a full disk (it was "locked", or not reported at all when only the final flush failed), and a save whose files can't all be written is no longer committed over the good one. On Windows, committing a save tries again for up to two seconds while a virus scanner, the search indexer or a sync client holds a file in the save folder, instead of failing the save.
- Closing the window, or Quit in the menu, while the game is committing a save lets the save finish first (it takes well under a second) instead of cutting it short and losing the newest progress.
- The "auto" language on Windows follows Windows' display language, not the regional format settings: English Windows set to Dutch or German formats no longer plays the game in Dutch or German.
- Windows: the game's timed waits end on time (the program asks for a 1 ms system timer): a 5 ms wait took 15.6 ms and a frame-long one about 22 ms, which could cost frames and stretch loads.
- Controller rumble follows the game's strength (its low and high bands on the heavy and light motors) instead of on at full strength or off: faint effects are felt and strong ones stand out.
- Settings menu: "Quit the game" asks first ("Keep playing" is focused; Esc or the controller's cancel button keeps playing), so a press meant for Close no longer loses what the game hasn't saved.
- A thread the system refuses to start now stops the game with the reason and what to do, instead of leaving a frozen window with nothing in the log.
- An error nothing caught (an exception out of the runtime) is said in `captaintoad.log` as FATAL, with what it was and the build, instead of ending the game through the C library's abort with nothing logged.
- A missing shader pack ("the game draws nothing") is said in `captaintoad.log` too, not only on the console a player launching from the launcher never sees.
- Extracting the game from NSP files: an extraction that stops part way (a full drive, an add-on pack without its data) no longer leaves up to 2 GB behind in the work folder.
- The launcher: a build that fails because the drive filled up says so, naming the drive and its free space (it said only "failed (exit code 1)", with "No space left on device" in build.log), and its text wraps only between words (a file type such as `.wbfs` was split as "(." and "wbfs").
- Windows: the data folder's `.lock` file is no longer left behind after the game closes. It is deleted when it is let go, by the game or by Windows however the game ends, as in Billy Hatcher; a player took the one left there for a sign the game hadn't closed properly.
- The launcher says how long the first build takes for this game, as the README does: half an hour or more, longer on a slower PC or one busy with other work. It said "a few minutes, up to 15 on a slower computer", as for every game, and a first build took 40 minutes on a busy PC.
- The README and the downloads' READMEs say that `QILIN_SAVE_DIR` (the launcher's) names the data folder too, after `TOAD_SAVE_DIR`.
- Android: every release now has an APK (`-android.apk`) that lifts and builds the game on the phone from your own extracted game, with no PC needed (README's Android section). It's signed with the same key every release, so updates install over it; an earlier preview APK must be uninstalled first. The Android runtime is now linked without OpenGL ES (the game draws with Vulkan): with it, the phone's build of the game couldn't link. CI builds the APK and runs its on-device toolchain (the lifter's Python, the compiler and the linker) in an Android emulator.

## [0.2.9] - 2026-12-16

- The build's version and platform are now the first line of every log and crash report, and of the message printed for a mistake on the command line.
- The settings menu now takes controller and keyboard input every time it is opened, not only the first time (Toy Commander QilinRecomp issue #11, the same menu).
- Controls page: "Defaults: face buttons by label" follows the letters printed on the pad used last. On a Switch Pro Controller or Joy-Cons it no longer swaps A with B and X with Y (it now gives the same as "by position"), and a GameCube-style pad's B and X land on the right buttons. Xbox and PlayStation pads are unchanged. The default bindings ("by position") were already right on Nintendo pads; saved bindings are kept as they are.
- Controls page: a face button is shown with the letter the connected pad prints on it (a Switch Pro Controller's A shows as "Pad A", where it used to show as "Pad B"). The settings file still names the buttons by place, as an Xbox pad does.
- Controls page: pushing the left stick while a button waits to be set no longer binds the D-pad direction (which the stick doesn't press in the game); the stick is ignored there, and the D-pad, the other buttons and the triggers bind as before.
- The game starts on more machines: where the game's memory goes is chosen at start-up to fit the machine (including Android and ARM64 Linux with a 39-bit address space), with fallbacks and a clear error saying what to do when nothing fits, instead of fixed addresses. The log says which layout was used.
- Saves are safer: a save can no longer be written outside the save folder on Windows, a file name that isn't UTF-8 no longer crashes the game, large saves are written at the right place on Windows, and a full disk is reported to the game instead of a save that only looks written.
- Running out of memory is logged with advice and answered as the Switch would, instead of crashing the game.
- macOS and iOS: the "auto" language follows the system's preferred language instead of always English. The README and the usage message list every run option and the accepted language codes.
- Lifting the game is quicker: each function is disassembled in one go rather than one instruction at a time.

## [0.2.8] - 2026-12-15

- Include the runtime and player-kit fixes integrated on main since the last release candidate.

## [0.2.4] - 2026-12-14

- Fix Windows launchers reporting a complete player kit as incomplete
- Fix a compiler error in the desktop launcher build
- Handle long Windows launcher input and tool paths
- Fix Windows launcher reopening player kit files
- Publish display state only after a successful present
- Recover playback across audio device and queue changes
- Keep the active Android game intact until its replacement is ready
- Recover Android on-device builds and serialize game imports
- Keep settings navigation in focus and consume picture preview presses
- Route Escape to active settings widgets and reset menu state between visits
- Track settings shortcuts in event order and honor binding deadlines
- Keep settings menus usable after resizing, reopening and controller changes
- Fix Vulkan settings menu initialization and format recovery
- Select a compute-capable Vulkan queue from complete device lists
- Use FSR only for supported viewport upscaling
- Synchronize frame readback and skip targets without rendered pixels
- Preserve PNGs through failed replacement and report blocked texture dumps
- Preserve captures when optional logs or output paths are unusable
- Recover audio when the default output cannot start
- Retry SDL audio with the normal buffer when low latency fails to start
- Return Nintendo SDL audio to the preferred output after reconnect
- Adapt audio buffering to larger callbacks and device changes during pause
- Clear paused audio and restart playback with fresh samples
- Keep Nintendo gameplay controls neutral after settings and focus changes
- Expire stale Wii motion sources and preserve sensor activity order

## [0.2.3] - 2026-12-14

### Fixed

- Fixed Windows launchers reporting a complete player kit as incomplete when opening the icon object or another file with an extended-length path.

## [0.2.2] - 2026-12-13

## [0.2.1] - 2026-12-12

### Fixed

- Fixed sharp lighting seams in the opening ruins by zero-filling short vertex streams for non-indexed draws.
- Mouse movement and clicks no longer activate the blue aiming ring. The right-stick pointer is off by default and can be enabled in Controls.

## [0.2.0] - 2026-12-12

### Added

- **AMD FSR 3.1.6** with Native AA, Quality, Balanced, and Performance modes. Temporal upscaling runs before the game draws the HUD. Optional frame generation inserts one frame between game frames when the display refresh rate supports it.
- **Original** in Display settings lets you compare the original presentation with your settings. Options that take effect at launch stay active during the comparison.
- **RecompLauncher and recomp.board support** for the player kits.

### Fixed

- **Lighting and contrast** now use the game’s sRGB render-target views correctly.
- **Internal resolutions and ultrawide rendering** now size the 3D scene to the frame buffer while preserving the game’s dynamic resolution. The effect texture pool is sized from the game’s measured use.
- **Pointer visibility** now follows input, and the pointer stays hidden until used.

## [0.1.1] - 2026-12-12

Fixes from the first playtest of 0.1.0.

### Fixed

- **Crash at high internal resolutions:** the game's 100 MiB pool for effect textures (blur, HDR) is now sized for the frame buffer. Before, 400% at 21:9 ran it dry and the game crashed. The pool stops just under 2 GiB, the most the game can address. Past that, the internal resolution is lowered at start, and the log and the settings menu say so.
- **Black flicker with frame interpolation:** each drawn frame now prepares the scene exactly once. Before, preparing it twice swapped the game's double-buffered GPU data back onto the buffer the previous frame was still drawing from.
- **Crash at a high frame rate without interpolation:** frames that only draw are now prepared too, so their per-frame effect textures are returned.
- **Starting in handheld mode** when the settings say docked.
- **21:9 not filling an ultrawide screen:** a 21:9 or 32:9 setting within 3% of the display's real shape uses the display's exact shape (3440x1440 is 2.39, not 2.33), and the HUD's widening follows it. Fullscreen opens at the monitor's own mode from the first frame.
- **macOS 26:** the game starts. macOS 26 reserves address space at a random place before the game runs, so the guest's memory has moved above it, and the game starts itself again if the system's memory is still in the way.

### Changed

- **Settings that apply while playing:** console mode (docked and handheld switch live, as on the console), HUD placement, sound device and sound latency. Aspect ratio, internal resolution, language, graphics device and speakers still apply at the next start: the game reads them once, at boot.

## [0.1.0] - 2026-12-11

The first release: a Windows download.

### Start

- **The game files, read from your own dumps** (`tools/switch/nsp.py`): PFS0 containers, NCA headers (AES-XTS) and key areas, title keys, AES-CTR sections, BKTR update patches over the base game's RomFS, RomFS listing and extraction, ExeFS extraction. Keys are read from the files you name, each time, and never written anywhere.
- **The modules inspected** (`tools/switch/nso_info.py`): NSO segments (LZ4), MOD0, the dynamic section, symbols and relocations, SDK version strings, and the instruction mix. What the game is made of: [docs/switch-analysis.md](docs/switch-analysis.md). The port is built from the 1.3.0 update, whose `main` is 64-bit with a full symbol table (the base game's is 32-bit).
- **The AArch64 lifter** (`recomp/`, `python -m recomp`): Captain Toad's `main` and `sdk` lift completely to C++ against `nx::CPU` (`runtime/include/nx/cpu.h`): 77,850 functions, 282 MB of C++, 0 unhandled instructions, 93 seconds. The contracts between the lifter, the runtime and its libraries: [docs/runtime-interfaces.md](docs/runtime-interfaces.md).
- **The family's front end** (`host/`): window, Vulkan 1.3, controllers, audio output, data folders (`qilin/<game>`, `TOAD_SAVE_DIR`), capture and post-processing, with their tests; CI on GCC 14, Clang 19, macOS, Windows and the sanitizers.
- **Checks without game files** (`tools/tests/switch_formats_test.py`): the container readers on containers made by the test, and the lifter's emitter on every instruction form the game uses (292). `tools/check_content.py` refuses game files, keys and generated code in a commit.

### Playing

- **The first course plays through to course clear**, from the title screen, on Windows. Every course (128, and the 20 picture pages) loads and plays when started directly with `TOAD_START_STAGE` (`tools/stage_list.py` lists them), with no crash or hang. The courses that drew a black 3D world (the colour-grading volume) and the two that froze on the start wipe are fixed.
- **The console's language and region** (`runtime/src/svc_settings.cpp`): the `set` service answers with the host's language by default, and the language is a setting.
- **NVN on Vulkan, correctness:**
  - textures keyed by a stable id carried in the game's structs, and living as long as their memory pool;
  - the upper-left window origin drawn the right way up;
  - a draw that samples its own render target reads a copy of it;
  - cube views of six-layer arrays (the ambient light);
  - render-target views (mip levels and layers);
  - storage buffers bound at the right offset (the font's glyphs, so menus and tutorials show text);
  - the alpha test (cut-outs);
  - depth clamp (shadow casters near the light) and rasterizer discard;
  - texel writes and reads through the tiling;
  - GPU timestamps;
  - small render targets in CPU-visible memory written back for the game to read (occlusion).
- **Pipelines:** built ahead on worker threads from a manifest, from an on-disk cache, and as graphics pipeline libraries, with dynamic state where the device has it. No draw waits for a pipeline to compile (`TOAD_PIPELINES`).
- **A first start without stutter, on every class of device** (with and without pipeline libraries and dynamic state): no draw skipped and no wait for a pipeline in play, from an empty cache. About 155 pipelines are built at boot in 2-4 s; the rest wait only behind a loading screen. The cache is 4-6 MB.
- **Shaders valid on every device:** under the Vulkan validation layers the attract replay shows no errors. Clip distances within the device's limit; integer vertex formats read through integer inputs (a vertex shader variant per integer-input mask, part of the pipeline key, so the saved pipeline keys are rebuilt once); `shaderImageGatherExtended` and `shaderDrawParameters` enabled where the device has them; new render targets start as zeros; a barrier before the pipeline progress bar's copy.
- **The lifter's NEON forms on the host's vectors** (`runtime/include/nx/simd.h`): FMLA, FMLS, FRECPS, FRSQRTS, FSQRT and TBL on SSE2 (FMA and SSSE3 where the compiler has them) and on NEON, bit-identical to the lane form; short call-heavy functions keep the plain form. The lift takes half the time.
- **Performance:** about 4.7 ms a frame in the first course, unpaced, on a desktop GPU, from about 41.5 ms at the first frame. Contributors:
  - only small targets copied back;
  - each sync waits for its own fence;
  - one submit a frame;
  - staging buffers reused;
  - read-backs from cached memory.
- **Sound:** streamed music plays across its block boundaries without gaps.
- **Sound under load:** the audio frame pump runs at the host's priority for sound (Windows time critical, Linux SCHED_FIFO or nice where allowed, macOS user-interactive), and the game's thread holding the renderer's lock runs at that priority while it holds it. The pump no longer logs or allocates on its own thread. After a hold-up too long to make up it refills the output at once rather than leaving a second gap, and the `audio:` lines say how late the pump was held at most. The output queue adapts its buffer-ahead: 20 ms more each time it runs dry (200 ms at most), 10 ms back after each calm 30 s, never under the latency setting; after running dry it plays again once half its target has gathered.
- **Scene changes without a hitch:** the boot, a course's load and the effects swaps that come with scene changes cost one 60-80 ms frame each, now about 20 ms or less. The NVN objects' types are tagged, so a memory pool going away no longer looks at every object through `dynamic_cast`, and each pool knows its textures. While a game thread waits for its sound thread (`nn::atk`'s command replies, an effect's memory pool attaching), the audio frame pump runs the next frames as soon as the sound thread has answered, up to 20 ms ahead of their time (the `audio:` lines count them as hurried).
- **Even frames:** the pacer's wait for each flip ends on time on a busy host: the thread rises to time critical for the wait and spins its last half millisecond, where a yield had handed the processor away and come back 10-20 ms late. With vsync off or a variable refresh each frame goes to the display at its flip, not as soon as it is drawn. `TOAD_GPU_TIMING` gains `flip_ms`, the time between the game's flips (`game_ms` is when the game finished each frame, which varies with its work).
- **Auto exposure at every frame rate:** `agl::pfx::AutoExposure` adapts once per 60 Hz step at 30, 120 and the other caps, as at 60 (it had adapted once per frame drawn, so 30 fps under-exposed and 120 over-exposed against 60).
- **Input:** two-player seating, the keyboard split between players, stick and recentre motion, and the mouse's right button.
- **Saves:** written so that a crash during a save leaves the previous one intact.
- **Player kit:** lifts `main` with its dispatched list. Messages for a fresh install now say what to do. The README goes from source to playing.
- **Tools for testing and debugging:**
  - `TOAD_START_STAGE`, `TOAD_STUB_REPORT`, `TOAD_CALL_TRACE`, `TOAD_RENDER_DUMP_INPUTS`, `TOAD_GPU_TIMING`, `TOAD_PACING=off` and `TOAD_AUDIO_CAPTURE`/`TOAD_AUDIO_TRACE`;
  - the lifter's optimisations behind options, with a differential test.
- **Builds:** the Windows executable is linked at a fixed base, so the guest's memory reservations succeed every start.
- **Replays that play the same every run:** under `TOAD_REPLAY` the game's threads take turns on the replay clock (`TOAD_REPLAY_THREADS=free` turns this off, for timing).
- **The lifter held to the architecture** (`tools/tests/cpu_semantics_test.py`): a reference model written from the Arm ARM pseudocode (`tools/tests/cpu_ref.cpp`, decoding the instruction word itself) runs against the lifted code for every floating-point, AdvSIMD and flag-setting operand shape the game uses (505), from random and edge-case inputs. It found and fixed: FRECPE / FRSQRTE returned 1 / x and 1 / sqrt(x) instead of the architecture's 8-bit estimates (`nx::frecpe`, `nx::frsqrte`), so the FRECPS / FRSQRTS refinements the game runs on them came out different from the console; SQRSHRN / SQRSHRUN from 64-bit lanes wrapped instead of saturating near the top of the range; FMAX / FMIN returned the wrong operand's NaN. Neither module changes FPCR's rounding, flush-to-zero or default-NaN modes, so nearest-even without flushing is the whole model.
