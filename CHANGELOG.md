# Changelog

Changes made after the first public release are listed here.

## 0.3.4

### Added
- A Mod Options setting, "Normal Dimensional Depot Uploaders sink overflow too" (off by default). When it's on, normal Dimensional Depot Uploaders sink their overflow into the AWESOME Sink by the same rules as a Dimensional Sinking Depot, but never need power, and their window gets the AWESOME Sink tab. The Dimensional Sinking Depot is then hidden from the build menu; Sinking Depots you already built keep working. While it's hidden, blueprints containing Sinking Depots can't be placed and the build gun can't sample one. On a dedicated server: `SinkingDepot.Set VanillaUploadersSink on`.
- Replace a Dimensional Depot Uploader with a Dimensional Sinking Depot in place, or the other way round, with the build gun: aim at the building while holding the key that makes splitters replace in place (snap to guidelines, Left Ctrl by default). The buffered items and the belt carry over. As with any upgrade in the game, you pay for the new building and get the old one's cost back; going to a normal uploader also removes the power wires and gives their cable back. Without the key, aiming at the other kind stacks on top as before. While the Sinking Depot is hidden by the setting above, only Sinking Depots can be replaced (with normal uploaders).

### Fixed
- On Linux dedicated servers, Dimensional Sinking Depots loaded from a save are now recognised as such, so one painted with the FICSIT default swatch keeps it instead of going back to the mod's white and orange (the Windows side of this was fixed in 0.3.2).

## 0.3.3

### Fixed
- With AnyStorageDepot installed, the game could crash ("Assertion failed: IsInGameThread()") while a Dimensional Sinking Depot had items waiting. The Sinking Depot now reads the Dimensional Depot's contents only on the game thread, so other mods' changes to that code are safe. This affected every version.
- With AnyStorageDepot installed, outside dedicated servers, a Dimensional Sinking Depot could treat the Dimensional Depot as full too early and sink items it still had room for, because the count it read included your storage containers. It now checks the Dimensional Depot's own contents.

## 0.3.2

### Fixed
- On Windows (the game and Windows dedicated servers), loading a save no longer reads the wrong memory for every Dimensional Depot Uploader in it (present since 0.1.0). No crash from it is known, but it could have caused one. Because of it, the mod could also fail to recognise Dimensional Sinking Depots coming from the save, so one painted with the FICSIT default swatch could go back to the mod's white and orange after loading. Linux dedicated servers never read the wrong memory, but the repaint most likely still happens there; a fix is planned.

## 0.3.1

### Fixed
- The tab names in the Dimensional Sinking Depot's window are no longer cut off ("Dimensional Sinking I...", "FICSIT AWESOME Sin..."). The tab buttons are now as wide as their names.

## 0.3.0

### Added
- An AWESOME Sink tab in the Dimensional Sinking Depot's window: points until the next coupon on both tracks, the number of coupons ready to print, and a Print Coupons button that prints every coupon that fits into your inventory (the rest stay available). Printing needs you within 30 m of the building. Switch tabs with the mouse or the gamepad bumpers.

## 0.2.0

### Added
- `/sinkingdepot convert` (in chat, single player or host) and `SinkingDepot.ConvertAll` (dedicated server console)
  turn every Dimensional Sinking Depot into a normal Dimensional Depot Uploader, keeping its belt, paint and buffered
  items, so the mod can be removed without losing them. It explains what it will do first, and asks whether to save a
  backup.
- `/sinkingdepot undo` and `SinkingDepot.UndoConvert` turn the uploaders from the last conversion back, for free,
  with their power wires where possible. The undo information is kept in the save.
- `Tools/convert_to_vanilla.py`: the same conversion for a save or blueprint file, without the game.

## 0.1.2

### Fixed
- Works with Satisfactory 1.2.5.1 (build 520140) and SML 3.12.1. Game update 1.2.5.1 changed the memory layout of the building this mod extends, so 0.1.1 read the wrong data on that game version and would very likely crash when loading a save with a Dimensional Sinking Depot. 0.1.2 is built for the new layout. It needs game build 520140 or newer and SML 3.12.1 or newer.

## 0.1.1

### Changed
- The build menu and unlock icon is now a render of the building itself, grinder running, in the same style as the game's own building icons. Before, it was a drawing close to the mod logo.
- Small performance improvements, with no change in behaviour:
  - With the power setting off (the default), a Dimensional Sinking Depot no longer takes a lock shared by all Sinking Depots on every factory tick.
  - Empty slots in the building's buffer are skipped instead of being copied every tick.
  - If the grinder window material ever fails to load, it's tried once instead of on every grinder update.
  - Vanilla uploaders now pay a single class check when they're placed or loaded, instead of three.

### Development
- New development-only test, `-SinkingDepotRegression`. It checks the building's setup, exact sink points, the grinder window, the power setting, and sinking straight off a belt when the building can't keep up. It's compiled out of release builds.
