# Changelog

## Unreleased

### Added
- **Light gun for player 2**: Settings > Player 2 controller now offers GunCon and Justifier. Player 2
  aims with their own Wii Remote (sensor bar), which has its own blue crosshair and its own buttons
  from the Button mapping screen. Player 1 keeps the GamePad touch screen or the first other
  Wii Remote. Not available on a multitap.
- **Adjust picture...** (in a game's menu, under Screen): **Zoom** (50% to 200%), **Picture width**
  and **Picture height** (50% to 200%) and **Move the picture** (left / right, up / down). Each
  option opens with the game on the screen, so you see the change as you make it. It is saved per
  game, Y puts an option back to normal and holding left / right makes the
  step bigger. A bezel image stays in place and only grows with a zoom above 100%.
- **4:3 Zoom**, a new Aspect: 4:3 with the zoom at 110%. It takes the place of Auto zoom, so games
  that used Auto zoom now open in 4:3 Zoom.
- **Six new ways to show the games**, next to the carousel (Settings > View, or X in the games list):
  **Cover Flow** (the covers beside the chosen one are turned towards it, with a reflection),
  **Wheel** (the covers follow a big circle), **Stack** (the chosen game on top of a stack, with its
  name, details and a Play button beside it), **Bar** (a row of icons, the chosen one bigger),
  **Poster** (the chosen cover, blurred, fills the screen behind a row of covers and the game's name)
  and **Two rows** (two rows of covers; left / right go by columns and up / down change the row).
  They move and are chosen like the carousel.
- **log.txt now lists the cheats**: when a game opens, each of its cheats with its name, on / off and
  the start of its code, and a line whenever one is turned on or off.

### Changed
- The default hotkey button is now L3 (press the left stick) instead of − (Select), which the
  game also sees. Settings you already saved keep their hotkey button; "Restore default layout"
  in Settings > Hotkeys switches to L3.
- The brightness (glow) effect no longer spills past the edges of the picture onto the border.

### Removed
- The Widescreen (16:9) setting. It only worked for the few games that have a widescreen cheat.
- Copying a save from one memory card to another (X in the Memory cards screen). A save put on the
  card of a different game could make that game show wrong text on screen. Saves can still be
  viewed and deleted, and a card file copied by hand to `WiiUStation/saves` still works.

### Fixed
- A USB drive that is not FAT32 (for example one formatted by the Wii U) is now opened once and then
  left alone, instead of being read again every time the menu opens.
- Some Settings rows showed the name of the next row.
- Light gun games (GunCon, Justifier) now follow the Wii Remote + Nunchuk button mapping. It was
  saved but ignored: B always shot and A always reloaded. Square is the trigger, Triangle reloads,
  Circle and Cross are the gun's A and B, Start is Start (the default layout keeps B to shoot and
  A to reload). The mapping screen names these buttons when the controller is a light gun.

## v1.0.8

### Added
- **Controller auto-off** (Settings): how long a Wii Remote or Pro Controller stays on without any
  button pressed: never (the default), 5, 10, 15 or 30 minutes, or 1 hour. Controllers no longer
  disconnect after the system's own 5 minutes.
- A warning the first time the Cheats section is opened: cheats can have unpredictable effects
  (freezes, graphical glitches, corrupted saves), so back up your saves first, and some codes may not
  work depending on the game version.
- RetroAchievements > **Clear icon cache**, which also shows how much space the icons take.

### Changed
- The games list hides the folders the system creates on a drive (such as System Volume
  Information) and, at the root of the SD card or a USB drive, the folders that have no games.
- RetroAchievements icons are kept in one folder per game (`ra_badges/<game>`) and the cache is kept
  under 20 MB: the games not used for the longest are removed first, and the loose files of older
  versions are deleted. Icons that are needed again are downloaded again.

### Fixed
- A game reading or writing memory a PlayStation does not have (seen with some cheats on) closed the
  app with a crash screen. The access is now skipped and the game goes on.
- Resident Evil 3: a black screen that never went away after pressing L2 or picking up an item. The
  emulated CD drive could get stuck "seeking" and then refused every Pause from the game. This fix
  is for every game, not only this one.

## v1.0.7

### Added
- Two USB drives at once (`usb:` and `usb2:`). The game list shows the SD card and every USB
  drive that is set up together. Drives can be plugged in or taken out at any time: they are
  checked again when the home screen or the game list opens.
- The games folder setup asks for the second drive's folder (or you can skip it). Settings has a
  new "USB 2 games folder" item.

### Improved
- RetroAchievements icons no longer slow the game down: they are downloaded only when a screen
  needs them, never in the background while a game runs, and are read from the card by a thread
  of their own.

## v1.0.6

### Fixed
- Cheats turned on from the menu now take effect in the game right away. They showed "On" but
  were never enabled in the emulator, so they only worked if the `.cht` file was edited by hand.
- A frame-rate dip after closing the emulator menu with Frameskip on Auto: the sound buffer is
  now primed when the game resumes, so the emulator no longer skips frames while it refills.
- Pressing left on Settings in the in-game menu went up to the Achievements card instead of
  Games; left and right now stay in the same row.
- Cheats from a previous game no longer carry over when a new game's cheat file is loaded.

## v1.0.5

### New
- **RetroAchievements** (softcore): log in with your account, see a card with the game and your
  progress when it starts, and a card with the icon and a chime when you unlock an achievement.
  A game's list shows the icons, the date and time of each unlock and has five sort orders (Y).
  The **Achievements** card on the home screen shows your progress in every PlayStation game, and
  A opens that game's list.
- **Wii Remote light gun**: aim a Wii Remote at the screen in GunCon / Justifier games (B shoots,
  A reloads), with Aim X / Y correction.
- **New borders**: Solid frame (24 colours, solid or gradient), Game bezel (The Bezel Project) and
  Blurred cover. The Ambient border was removed.
- **Menu background animations**: shapes, waves and snow, with a themed logo and more cover
  launch effects. The GamePad touch panel has 7 buttons.
- **Video renderer** option: P.E.Op.S. or Unai (experimental). Frameskip 1 to 5, V-Sync "Always".
- **Reset all settings** option.
- Translations for the new texts (9 languages).

### Changed defaults (new installs and "Reset all settings")
- Frameskip: Auto. V-Sync: Auto.
- Border: Solid frame, light grey with a gradient.
- The DualShock starts in analog mode in games that support it (for example Crash Bandicoot 2).

### Fixed
- Achievements never triggered on the Wii U: memory reads on big-endian hosts returned 0 (rcheevos).
- A malformed ISO could make the game ID reader read past the end of a sector.
- A malformed PBP could make the game ID reader read past its buffer or follow a wrapped offset.
- An M3U playlist that lists itself, or two that list each other, no longer overflows the stack.
- Disc image offsets are 64-bit, and a failed memory allocation or a corrupt `ids.txt` no longer
  crashes the app.
- Updates and downloads no longer remove the current file before the new one is in place, and a
  failed replacement puts the old file back. A downloaded update must be a Wii U app (`WUHB`);
  the game database must be complete before it replaces the old one; a cover that cannot be saved
  is no longer reported as downloaded.

### Faster
- The text of the achievement card and of on-screen messages is made once instead of every frame.
- The game picture uses three textures in turn, so the console does not wait for the GPU before
  each upload.
- Achievements load lightly (icons one per frame, only the rows on screen).
- Logs and settings are no longer written to the SD card during gameplay, which avoids stutter on slow cards.
