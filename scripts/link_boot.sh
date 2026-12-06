#!/usr/bin/env bash
# Link the headless boot executable (M3a): runtime objects + generated game objects.
cd "$(dirname "$0")/.."
Z=".venv/Scripts/python -m ziglang cc"
RT="build/rt/loader.o build/rt/dispatch.o build/rt/kernel.o build/rt/ipc.o build/rt/fnprof.o build/rt/log.o build/rt/platform_windows.o \
 build/rt/services_fs.o build/rt/services_romfs_virtual.o build/rt/services_game_files.o build/rt/services_am.o build/rt/services_acc.o build/rt/services_time.o \
 build/rt/services_hid_set.o build/rt/services_misc.o build/rt/hle_heaps.o build/rt/hle_pl.o build/rt/hle_vi.o build/rt/hle_nvn_boot.o build/rt/hle_fibers.o build/rt/hle_dpad_shortcuts.o build/rt/hle_framepace.o build/rt/hle_foliage_distance.o build/rt/hle_foliage_pool.o build/rt/hle_graphics.o build/rt/hle_cheats_options.o build/rt/hle_cheats_combat.o build/rt/hle_cheats_rewards.o build/rt/hle_cheats_enemy_health.o build/rt/hle_title_exit.o build/rt/hle_system_exit.o build/rt/hle_desktop_exit_caption.o build/rt/hle_expanded_saves.o build/rt/hle_expanded_save_scan.o build/rt/hle_quickstep_native.o build/rt/hle_quickstep_picker.o build/rt/hle_quickstep_save.o build/rt/hle_quickstep_slot.o build/rt/hle_quickstep_stats.o build/rt/hle_quickstep_stats_ui.o build/rt/hle_quickstep_ui_memory.o build/rt/hle_achievements.o build/rt/host_rl_achievements_sdk.o \
 build/rt/host_stubs.o build/rt/host_settings_boot.o build/rt/host_gamelib_static.o build/rt/host_main_boot.o build/rt/diag_diag.o build/rt/diag_sampler.o build/rt/diag_watchdog.o build/rt/diag_crashdump.o"
$Z -o build/xcde_boot.exe $RT build/obj/main/*.o build/obj/sdk/*.o -march=x86_64_v2 -lwinmm -ldbghelp -Wl,--stack,268435456 2> build/link.err
rc=$?; grep "undefined symbol" build/link.err | sed 's/.*undefined symbol: //' | sort -u | head -30; exit $rc
