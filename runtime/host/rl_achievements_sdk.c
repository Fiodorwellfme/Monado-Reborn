// [XCDE] The Recomp Achievements SDK (third_party/rl_achievements, unmodified) as one translation unit, so each build
// path adds one runtime unit instead of rcheevos' twenty files. The unit needs the SDK's include paths (see
// third_party/rl_achievements/README.md); every build path passes them, with -fvisibility=hidden: a release Linux
// runtime exports its symbols (-rdynamic) and this cJSON / rcheevos copy must not interpose on a Vulkan layer's own.
// RC_DISABLE_LUA: as upstream's CMakeLists.txt (no Lua in memory rules).
#define RC_DISABLE_LUA 1
#if defined(__clang__)
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#endif

#include "rl_achievements/sdk/third_party/rcheevos/src/util/md5.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/util/rc_compat.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/util/rc_util.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/util/rc_version.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_alloc.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_condition.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_condset.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_consoleinfo.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_format.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_lboard.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_memref.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_operand.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_richpresence.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_runtime.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_runtime_progress.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_trigger.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_typed_value.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_validate.c"
#include "rl_achievements/sdk/third_party/rcheevos/src/runtime/rc_value.c"
#include "rl_achievements/sdk/third_party/cjson/cJSON.c"
#include "rl_achievements/sdk/src/rl_achievements.c"
