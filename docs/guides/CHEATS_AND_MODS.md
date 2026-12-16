# Cheats and mods

Most of these features come from [Monado II](https://github.com/brendonbusker/Monado-II) (MIT, commit `69e593a`). It forked
from the same Monado code base and targets the same Xenoblade Chronicles: Definitive Edition 2.0.0 executable, so its
hook sites apply unchanged. Every hook in `games/xcde/patches.py` still names the original instruction word it
expects, and code generation stops if one differs. The Monado II task tags (LINUX-033, -035/036, -039/040/044, -072,
-129) are kept in the comments so later upstream changes can be matched.

Native save formats are unchanged throughout.

## Cheats (F1 → Cheats / Trucos)

Every cheat sits behind a master switch, `cheats_enabled` in `xcde.ini` (the launcher's **Enable cheats** checkbox, at the top of its Cheats tab), and it starts off. An `xcde.ini` from before this switch, with cheats already turned on and no `cheats_enabled` key, is treated as enabled, so existing setups keep working with nothing to re-pick; the switch starts off only when no cheats are configured. While it is off no cheat is active — the game plays as originally intended, the F1 menu has no Cheats tab, and the launcher shows every option on its Cheats tab greyed out (the configured values are kept and apply again once cheats are enabled). Features that give no advantage — the 99 save slots, auto-loot, suppressed loot notifications and the overflow stash — are not cheats: they live on the separate **Quality of life** tab (in both the launcher and the F1 menu) and are not gated by this switch. Each cheat also starts off individually. Changes apply at once during play; **Apply** writes them to `xcde.ini` for the next start.

| Option | `xcde.ini` keys | Effect |
|---|---|---|
| Party damage dealt | `cheat_damage_dealt`, `cheat_damage_dealt_percent` | Scales positive hit damage from party members (AI included) to enemies. |
| Party damage received | `cheat_damage_received`, `cheat_damage_received_percent` | Scales positive hit damage from enemies to party members. |
| Enemy health | `cheat_enemy_health`, `cheat_enemy_health_percent` | Scales enemies' maximum HP (10–2000 %). Live changes keep the remaining HP fraction. Small health bars keep a safety minimum of 100 HP for scripted phases. |
| EXP / AP / SP gained | `cheat_exp`, `cheat_ap`, `cheat_sp` (+ `_percent`) | Scales new awards. Native eligibility, level-ups and caps still apply. Expert Mode's EXP transfer is not scaled again. |
| Gold gained | `cheat_gold`, `cheat_gold_percent` | Scales new positive gold gains. Spending is unchanged. |
| Quest material drop rate | `cheat_quest_material_drops`, `cheat_quest_material_drops_percent` | Boosts existing enemy chest material rolls while an active quest still needs the item. Rates cap at 100%; chest rarity, field collectibles and scripted rewards are unchanged. |
| Party affinity gained | `cheat_party_affinity`, `cheat_party_affinity_percent` | Boosts new affinity gains between party members (1x–20x). Native caps, affinity losses and regional affinity are unchanged. |
| Affinity Coins gained | `cheat_affinity_coins`, `cheat_affinity_coins_percent` | Scales the coins from level-ups (one per level above a character's highest so far) and the story's coin rewards. The 999 cap still applies. |
| Arts Coins gained | `cheat_arts_coins`, `cheat_arts_coins_percent` | Future Connected only: scales Arts Coin gains. The 99 cap still applies. |
| Collectibles per pickup | `cheat_collectibles`, `cheat_collectibles_percent` | Items received from each collection point (natively 1). Stacks still stop at 99. |
| Enemy chest materials | `cheat_materials`, `cheat_materials_percent` | Items from each enemy chest material roll (natively 1). Drop chances, the quest material boost and the 99 stack cap are unchanged. |
| Valuables gained | `cheat_valuables`, `cheat_valuables_percent` | Valuables received (quest items, ether cylinders, trade goods), scaled where the game adds them to the bag. Whole items only; the 99 stack cap is unchanged. |
| Time Attack Noponstones gained | `cheat_noponstones`, `cheat_noponstones_percent` | Noponstones for a cleared Time Attack stage, including the rank bonus. The game's balance cap still applies. |
| Collectible pickup range | `cheat_collect_range`, `cheat_collect_range_percent` | Multiplies the distance (natively 2.3) from which a collection point is picked up. |
| Enemy chests | `cheat_chest_tier` (0 = the game's roll, 1 = always silver, 2 = always gold) | Replaces the tier of every chest a defeated enemy drops. Enemies that drop no chest still drop none. |
| No fall damage | `cheat_no_fall_damage` | Ordinary landing damage for party characters is skipped. Forced or scripted deaths still happen. |
| No crystal mining delay | `cheat_mine_no_delay` | Crystal deposits (ether/gem mines) can be mined again as soon as the mining action ends, instead of after the game's 1-second cooldown. The mining action, the crystals obtained and the respawn after depletion are unchanged. |
| High jump | `cheat_high_jump` | Jump height x8, the community "jump x8" code adapted to the 2.0.0 main. The game still computes the impulse, resolves collisions and lands the character. |
| Camera follows jumps | `camera_follow_jump` | Raises the field camera's vertical look target with the controlled character's jump, so an 8x jump stays in view. The game still computes the camera position, pitch, collisions and cutscenes. |

Multipliers are percentages: 100 = 1.00x, from 0 to 2000 (enemy health from 10; quest material drops, party affinity, coins, collectibles, materials, valuables, Noponstones and pickup range from 100). Anything malformed reads as 1x.
Counts of whole items and coins round down (1.5x of one item is still one). EXP, AP, SP, gold, affinity, coins and items
already earned stay in the save after a cheat is turned off. Damage over time and separate
status-effect paths are not covered.

The high jump is the XCDE community code for 1.1.2 (`040B0000 004E2F08 1E241000`, jump height x8). The 2.0.0 main
moved that jump-state instruction to `0x7000458fb8`; the recomp hooks the instruction instead of hardcoding 8.0, so
while the option is off the jump keeps its native 1.0 scale.

The native field camera keeps its vertical look target on the ground while a character jumps; with the 8x jump the
character leaves the frame. **Camera follows jumps** raises that target with the controlled leader's height each frame
(the game's own camera update then computes the position and pitch), and leaves menus, cutscenes and event cameras
alone. It is independent of the high jump option and off by default. `XCDE_CAM_TRACE=1` logs the followed values as
`[camera]` lines.

`XCDE_CHEAT_TRACE=1` logs each scaled hit, landing, jump-height scale, award, gold gain, party affinity gain, coin
gain, collection point and material count, forced chest tier and enemy maximum HP as a
`[cheats]` line, with native and scaled values. With the cheats off it still logs native hits and landings at 1x.
For quest materials it logs only rolls in the range where the multiplier could change the result, with the item ID,
slot, original and effective rates, and the game's `needed` result.

Monado II's movement-speed cheat was not ported: this recomp already has its own run speed (T270, F1 → Cheats).
The run speed multiplier does not affect climbing (ladders and vines use their own speed in the game), so
**Climbing speed** (`climb_speed`, F1 → Cheats or the launcher) scales that separately: Normal / Fast (1.5x) /
Very fast (2x), like run speed. The game still resolves the climb and its collisions.

## Exit to desktop

* **Title menu:** an *Exit to desktop* row below Options, in the title controller's spare row.
* **System menu (+):** the menu's unused seventh row, below Title Screen (the eighth, below *Monado Options*, when that
  row is present). It is enabled whenever Title Screen is.

Both use the game's own confirmation dialog (default No). A confirmed exit ends the process like the F1 menu's
*Exit the game* (`runtime/hle/host_exit.h`). Monado II waits for its LockExit-aware applet close instead, which this
recomp does not have. The save journal (`runtime/services/fs.c`) still restores the last committed save if a write
were ever cut short.

## Monado Options in the title and System menus

A *Monado Options* row, just above *Exit to desktop*, opens the same overlay as F1 (or Start + Select). The menu
stays open underneath and is still there when the overlay closes.

* **Title menu:** always inserted between the game's Options and *Exit to desktop*
  (`runtime/hle/title_exit_model.h`). When game progression unlocks all 6 native rows (8 items total across 7
  slots), the upper 6 slots scroll smoothly while keeping the bottom mode switch pinned to its divider slot.
* **System menu (+):** always present right below *Options* and above *Title Screen* (with *Exit to desktop*
  below *Title Screen*). Uses `rect_bar_08_mc` when present or an independent cloned 8th row so all 8 rows show
  at once without scrolling, falling back to native `ListCursor` scrolling if cloning is unavailable
  (`runtime/hle/system_exit.c`).

## Save files

The in-game **Save** and **Load** menus show four cards at a time. **Game autosave** and **Monado autosave**
appear first, followed by **Manual Save 1**, **Manual Save 2** and the remaining manual slots. You can load
either autosave. Only manual slots accept manual saves.

Open **Quality of life → Save** in the launcher or F1 menu. Monado autosave is off by default.

* **Monado autosave** shows an interval slider from 1 to 60 minutes in one-minute steps. The default is
  5 minutes. The timer starts over when you load a save or start a game. If saving is unavailable when
  the interval expires, Monado waits until the game permits it. The game keeps its own autosave triggers and file.
* **Autosaves to keep** sets the number of Monado saves per story from 1 to 10. The default is 1.
  When the history fills up, the next timed save replaces its oldest entry. Reducing the limit hides
  older entries without deleting them. Reopen **Load** after changing the limit to refresh the list.
  Turning the timer off leaves the saved history available.
* **Allow manual save deletion** is on by default. Both autosaves are protected.

In **Load**, highlight **Monado autosave**. Green arrows appear when more than one save is available.
Press **Left** or **Right** on the D-pad,
left stick or keyboard to cycle through the available saves. The newest is first. For example,
**2/3** shows the second newest of three saves. The list wraps in both directions. The **Save**
menu shows only the newest Monado save.

The launcher’s **99 manual save slots** setting is on by default. Turn it off
before starting the game to use three manual slots. Slots 4–99 stay on disk and reappear when you
re-enable them. Both autosaves remain available in either mode, and **Continue** checks the available saves.

In `xcde.ini`, use `monado_autosave`, `monado_autosave_minutes`, `monado_autosave_count`,
`manual_save_delete` and `save_slots_99`. The game uses `00a.sav`. Monado uses `01a.sav` through
`10a.sav`, sorted by the timestamp inside each save. Manual files keep their original names.

## Dedicated Quick Step gem slot (launcher → Controls)

Off by default (`quickstep_slot = 1` turns it on; turn it on before starting the game). In **Change Equipment**,
highlight the boots gem area and press Right: a small extra slot appears. Confirm opens the gem list, filtered to
Quick Step gems you own. Each character can hold one owned Quick Step gem there, separately for the main story
and Future Connected. The gem must not also be in ordinary equipment. *See Gem Effects* includes it. Use Submenu
→ Remove gem to clear the slot.

Assignments are stored per save file in a hidden `.monado-quickstep` folder inside the save mount
(`save/save_0/`). Back up the whole save folder, hidden files included, to keep them. Saves without that metadata
load normally with an empty slot.

## Mods (launcher → Mods, F1 → Mods)

Put each mod in `mods/<name>/romfs/...` (the Ryujinx / yuzu layout). Mods load from top to bottom, so when two mods
change the same file, the lower one wins. Code mods (exefs, `.pchtxt` / IPS) do not apply to recompiled code.
The one such patch localization mods need, growing the `GM_MEM_BDAT` pool from 12 MiB to 16 MiB,
is built in, so leave out their `exefs` folder.

The F1 Mods tab lists the same folders as the launcher's Mods tab, with on/off and Up/Down (`mod_<name>` and
`mod_order` in `xcde.ini`), plus what each mod changed in this run. The game's files are built into one image at
boot and the game keeps what it has loaded, so changes apply at the next start. **Restart game** (press twice)
saves the settings and starts the game again, back to the title screen; progress since the last in-game save is
lost. *Refresh list* picks up mod folders added or removed while the game runs.

Both tabs flag **conflicts**: files that more than one enabled mod ships, and BDAT values that more than one enabled
patch sets (below). Hover the count for the list and which mod wins each one.

### BDAT patches (stackable table edits)

Two mods that each replace the same `.bdat` file overwrite each other. A BDAT patch changes single values instead,
and the patches of every enabled mod are merged into the game's file at boot. Put them in `mods/<name>/bdat/`, named
after the table file they edit (`bdat/bdat_common.json` edits `romfs/bdat/bdat_common.bdat`, `bdat/gb/bdat_common_ms.json`
edits `romfs/bdat/gb/bdat_common_ms.bdat`). A mod can have a `bdat/` folder, a `romfs/` folder, or both.

`mods/<name>/bdat/bdat_ma0101.json` (Colony 9's enemies; row 101 is a new row copying row 12):

```json
{
  "_about": "keys starting with _ are ignored",
  "BTL_enelist0101": {
    "12": { "lv": 50, "hp": 9000 },
    "101": { "_from": 12, "lv": 60 }
  }
}
```

`mods/<name>/bdat/bdat_common.json` (an array column) and `mods/<name>/bdat/gb/bdat_common_ms.json` (English text):

```json
{ "ITM_equiplist": { "3": { "pc": [1, null, 1] } } }
```

```json
{ "MNU_title_ms": { "4": { "name": "New Journey" } } }
```

- Table → row ID (as the game numbers its rows) → column → new value. Names are case-sensitive, as the game spells
  them. When a table repeats a column name, `name#2` is the second one (`JNL_PCrelatelist` has two `on_pain6`).
- Numbers are checked against the column's type (u8, s16, …; decimals go to float columns). An array column takes
  `[...]`, where `null` keeps that element. Text columns take `"text"` (UTF-8, JSON escapes such as `\n` work); the
  game's text lives in the `_ms` tables of each language folder (`bdat/gb/` is English).
- **New rows** use the IDs right after a table's last row, in order (a gap stops them, and the rest are logged as
  unknown rows). A new row starts as zeros with empty text, or as a copy of another row with `"_from": <row ID>` (that
  row as it was before this file's values). Rows and tables cannot be removed, and a new row only does something
  when other tables (or the game) refer to its ID.
- Patches apply in the load order, on top of whichever copy of the file won (the game's or a mod's whole file). When
  two mods set the same value, or add the same new row ID, the lower one wins and the log says so (`[bdat] … b
  overrides a`). Every problem (an unknown table, row or column, a value out of range, bad text) is logged with
  `[bdat]` and skipped; the rest of the patch still applies.

To turn an existing whole-file mod into patches, `python tools/mods/bdat_make_patch.py --game targets/romfs --mod
mods/<name>` writes `mods/<name>/bdat/*.json` from its edited `.bdat` files (then remove `romfs/bdat` from the mod).
`python tools/mods/bdat_make_patch.py <original.bdat> <edited.bdat>` does one file. Numbers, text and rows added at
the end convert; what a patch cannot express (removed rows, added tables, a changed table layout) is listed, and that
file should stay a whole-file mod.
