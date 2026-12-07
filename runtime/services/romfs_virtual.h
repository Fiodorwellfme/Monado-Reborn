// Virtual RomFS image over a folder (runtime/services/romfs_virtual.c).  [XCDE]
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#define O_BINARY_FLAG 0x8000  // _O_BINARY
#else
#define O_BINARY_FLAG 0
#endif

bool rvfs_init(const char *dir, char *why, size_t why_size);
uint64_t rvfs_size(void);
int64_t rvfs_read(uint8_t *dst, uint64_t size, uint64_t off);
const char *rvfs_file_at(uint64_t off);

// [XCDE] Mods (mods/<name>/romfs) for the F1 Mods tab. Mods only apply when the image is built at boot.
#define RVFS_MODS_MAX 256
#define RVFS_MOD_NAME 96  // (= the xcde.ini mod_<name> limit in settings_ini.c)
typedef struct { char name[RVFS_MOD_NAME]; bool on; int replaced, added, bdat_cells; } RvfsMod;  // bdat_cells: BDAT patch values set
int rvfs_boot_mods(const RvfsMod **out);                      // every mod folder seen at boot, in load order
int rvfs_mod_folders(char (*names)[RVFS_MOD_NAME], int max);  // the mod folders now, in the current load order
const char *rvfs_mods_dir(char *buf, size_t size);            // the folder holding them ("mods" or XCDE_MODS_DIR)
