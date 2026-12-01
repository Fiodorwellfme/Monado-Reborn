# Toolchain file: zig cc / zig c++ as the C and C++ compilers (the same compiler the shell scripts use).
# The zig executable comes from the ziglang package in the project's .venv (pip install ziglang), unless
# ZIG_EXECUTABLE names one. ZIG_TARGET (e.g. x86_64-windows-gnu) cross-compiles; empty builds for the host.
set(MONADO_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
set(ZIG_EXECUTABLE "${ZIG_EXECUTABLE}" CACHE FILEPATH "zig executable (default: the ziglang package of .venv)")
set(ZIG_TARGET "${ZIG_TARGET}" CACHE STRING "zig -target triple (empty: the host)")
if(NOT ZIG_EXECUTABLE)
  if(CMAKE_HOST_WIN32)
    set(_monado_py "${MONADO_ROOT}/.venv/Scripts/python.exe")
  else()
    set(_monado_py "${MONADO_ROOT}/.venv/bin/python")
  endif()
  execute_process(COMMAND "${_monado_py}" -c "import ziglang, os; print(os.path.dirname(ziglang.__file__))"
                  OUTPUT_VARIABLE _monado_zig_dir OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE _monado_rc ERROR_QUIET)
  if(NOT _monado_rc EQUAL 0)
    message(FATAL_ERROR "zig not found: install it into the project venv (${_monado_py} -m pip install ziglang==0.17.1) "
                        "or pass -DZIG_EXECUTABLE=<path to zig>")
  endif()
  find_program(_monado_zig NAMES zig zig.exe HINTS "${_monado_zig_dir}" NO_DEFAULT_PATH REQUIRED)
  set(ZIG_EXECUTABLE "${_monado_zig}" CACHE FILEPATH "zig executable (default: the ziglang package of .venv)" FORCE)
endif()
set(CMAKE_C_COMPILER "${ZIG_EXECUTABLE}")
set(CMAKE_CXX_COMPILER "${ZIG_EXECUTABLE}")
if(ZIG_TARGET)
  set(CMAKE_C_COMPILER_ARG1 "cc -target ${ZIG_TARGET}")
  set(CMAKE_CXX_COMPILER_ARG1 "c++ -target ${ZIG_TARGET}")
  if(ZIG_TARGET MATCHES "windows")
    set(CMAKE_SYSTEM_NAME Windows)
  elseif(ZIG_TARGET MATCHES "linux")
    set(CMAKE_SYSTEM_NAME Linux)
  endif()
  set(CMAKE_SYSTEM_PROCESSOR x86_64)
elseif(CMAKE_HOST_WIN32)
  # Without -target zig builds its own runtime (compiler_rt: memset, memcpy...) for the build machine's CPU: on an
  # AVX-512 CI runner monado_fsr4.dll got an AVX-512 memset and crashed (c000001d) on players' CPUs without it.
  # An explicit target and CPU keep everything, zig's runtime included, at the x86-64-v2 the project requires.
  set(CMAKE_C_COMPILER_ARG1 "cc -target x86_64-windows-gnu -mcpu=x86_64_v2")
  set(CMAKE_CXX_COMPILER_ARG1 "c++ -target x86_64-windows-gnu -mcpu=x86_64_v2")
else()
  # Linux: the host target (the system's glibc, headers and pkg-config libraries), but the same CPU pin as Windows so
  # zig's own runtime (compiler_rt) is not built for the CI runner's CPU. -march in the compile flags still wins.
  set(CMAKE_C_COMPILER_ARG1 "cc -mcpu=x86_64_v2")
  set(CMAKE_CXX_COMPILER_ARG1 "c++ -mcpu=x86_64_v2")
endif()
set(MONADO_ZIG ON)
# (the compiler checks re-read this file in their own projects)
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES ZIG_EXECUTABLE ZIG_TARGET)
