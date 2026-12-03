# Changelog

## Unreleased

### Added
- Two USB drives at once. A FAT32 drive in each USB slot is now mounted: the first as `usb:` and
  the second as `usb2:`. The game list shows the SD card and every USB drive that is set up
  together (SD + USB1 + USB2); with one USB drive or only the SD card it works as before.
- USB drives can be plugged in or taken out at any time: when the home screen or the game list
  opens, the drives are checked again (one small read each). A new drive is mounted, a removed one
  is dropped and its games folder is left out of the list instead of showing an error.
- When a second USB drive is found during the games folder setup, you are asked for its folder,
  or you can skip it and go on with one drive. Settings has a "USB 2 games folder" item to
  choose it later (left: stop using it).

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
