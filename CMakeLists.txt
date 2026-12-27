cmake_minimum_required(VERSION 3.25)
if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET 13.3) # no effect on Linux
endif()
project(minibun LANGUAGES C CXX)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
  set(OS linux)
  set(FORMAT elf)
elseif(APPLE AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
  set(OS macos)
  set(FORMAT macho)
else()
  message(FATAL_ERROR "minibun works on x64 Linux and on Apple Silicon only")
endif()
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_C_STANDARD 17)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(STRICT -Wall -Wextra -Werror -Wshadow -Wconversion -Wsign-conversion -Wundef -Wvla -Wformat=2
           -Wimplicit-fallthrough -Wnull-dereference -Wdouble-promotion)
set(STRICT_C ${STRICT} -Wstrict-prototypes -Wmissing-prototypes -Wold-style-definition)
include(CheckCCompilerFlag)
check_c_compiler_flag(-Wmissing-variable-declarations HAS_VARIABLE_CHECK)
if(HAS_VARIABLE_CHECK)
  list(APPEND STRICT_C -Wmissing-variable-declarations) # each one is either static or in a header
endif()
set(STRICT_CXX ${STRICT} -Wpedantic -Wold-style-cast -Wnon-virtual-dtor -Woverloaded-virtual)

# ---- What runs inside the patched program.
set(RUNTIME_SOURCES
    src/startup/entry_point_${OS}.c
    src/target_program/memory_map_${OS}.c
    src/target_program/threads_${OS}.c
    src/compression/page_codec.c
    src/freezing/idle_detector.c
    src/freezing/page_eviction.c
    src/interception/system_calls_${OS}.c
    src/interception/touched_pages_${OS}.c
    src/freezing/page_restoring.c) # last, because it has the largest variables
# ---- The patcher, which contains the above. ${PATCHER} is its name, the rest are definitions for the runtime.
set(PATCHER_SOURCES src/patcher/command_line.cpp src/patcher/${FORMAT}.cpp)
if(OS STREQUAL linux)
# One block of position-independent code without libc or relocations. Its variables are right below it. They start as
# zeros, and are not in the file.
set(LAYOUT ${CMAKE_CURRENT_BINARY_DIR}/runtime.ld)
file(CONFIGURE OUTPUT ${LAYOUT} @ONLY CONTENT [[
SECTIONS {
  . = 0;
  .variables (NOLOAD) : { minibun_data = .; *(.bss .bss.* COMMON) }
  ASSERT(SIZEOF(.variables) <= 0x80000, "kDataSize in src/patcher/elf.cpp is too small")
  . = 0x80000;
  .image : { *(.head) *(.text .text.*) *(.rodata .rodata.*) minibun_image_end = .; }
  .initialized : { *(.data .data.* .got .got.plt) }
  ASSERT(SIZEOF(.initialized) == 0, "variables must start as zeros, and contain no addresses")
  /DISCARD/ : { *(*) }
}
]])
  set(FREESTANDING -O2 -ffreestanding -fPIE -fvisibility=hidden -mgeneral-regs-only -fno-stack-protector
                   -fcf-protection=none -fno-asynchronous-unwind-tables)
  set(RUNTIME_LINK -nostdlib -static -Wl,--build-id=none,--no-warn-rwx-segments,--no-relax -T ${LAYOUT})
else()
  # A dynamic library, which the patcher takes apart.
  set(LAYOUT "")
  set(FREESTANDING -O2 -fvisibility=hidden -fno-stack-protector -fno-asynchronous-unwind-tables)
  set(RUNTIME_LINK -dynamiclib -Wl,-fixup_chains,-no_data_const)
endif()
function(add_patcher PATCHER)
  set(RUNTIME ${PATCHER}-runtime)
  set(IMAGE ${CMAKE_CURRENT_BINARY_DIR}/${RUNTIME}.bin)
  add_executable(${RUNTIME} ${RUNTIME_SOURCES})
  target_compile_options(${RUNTIME} PRIVATE ${STRICT_C} ${FREESTANDING})
  target_compile_definitions(${RUNTIME} PRIVATE _GNU_SOURCE ${ARGN})
  target_link_options(${RUNTIME} PRIVATE ${RUNTIME_LINK})
  set_target_properties(${RUNTIME} PROPERTIES LINK_DEPENDS "${LAYOUT}")
  set(EXTRACT ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${RUNTIME}> ${IMAGE})
  if(OS STREQUAL linux)
    set(EXTRACT ${CMAKE_OBJCOPY} -O binary -j .image $<TARGET_FILE:${RUNTIME}> ${IMAGE})
  endif()
  add_custom_command(OUTPUT ${IMAGE} DEPENDS ${RUNTIME} COMMAND ${EXTRACT})
  add_executable(${PATCHER} ${PATCHER_SOURCES})
  target_compile_options(${PATCHER} PRIVATE ${STRICT_CXX})
  target_compile_definitions(${PATCHER} PRIVATE RUNTIME_IMAGE="${IMAGE}")
  set_property(SOURCE src/patcher/${FORMAT}.cpp APPEND PROPERTY OBJECT_DEPENDS ${IMAGE})
endfunction()
add_patcher(minibun)
install(TARGETS minibun)

# ---- Tests: ctest --test-dir build -j 4
# BUNS can list several versions of Bun: every program is then compiled and compared with each of them.
enable_testing()
find_program(BUN bun)
set(BUNS "${BUN}" CACHE STRING "Bun executables to test with")
# This one freezes at every opportunity, and finds mistakes that would otherwise take days to show up.
add_patcher(minibun-eager MINIBUN_EAGER)
# Once per page size: that of Linux, and that of Apple Silicon.
foreach(PAGE 4096 16384)
  add_library(compressor-${PAGE} OBJECT src/compression/page_codec.c)
  target_compile_options(compressor-${PAGE} PRIVATE ${STRICT_C} ${FREESTANDING})
  add_executable(runner-${PAGE} tests/runner.cpp $<TARGET_OBJECTS:compressor-${PAGE}>)
  target_compile_options(runner-${PAGE} PRIVATE ${STRICT_CXX})
  foreach(PART compressor-${PAGE} runner-${PAGE})
    target_compile_definitions(${PART} PRIVATE PAGE=${PAGE}UL)
  endforeach()
  add_test(NAME compressor-${PAGE} COMMAND runner-${PAGE} compressor)
endforeach()
add_executable(runner ALIAS runner-4096)
file(GLOB PROGRAMS CONFIGURE_DEPENDS tests/programs/*.js)
set(NUMBER 0)
foreach(ONE_BUN IN LISTS BUNS)
  execute_process(COMMAND ${ONE_BUN} --version OUTPUT_VARIABLE VERSION OUTPUT_STRIP_TRAILING_WHITESPACE
                  COMMAND_ERROR_IS_FATAL ANY)
  add_test(NAME ${VERSION}/patcher COMMAND runner patcher $<TARGET_FILE:minibun> ${ONE_BUN})
  add_test(NAME ${VERSION}/memory COMMAND runner memory $<TARGET_FILE:minibun> ${ONE_BUN})
  # Other programs running at the same time would keep its timers from being quiet.
  set_tests_properties(${VERSION}/memory PROPERTIES PROCESSORS 2)
  foreach(PROGRAM IN LISTS PROGRAMS)
    cmake_path(GET PROGRAM STEM NAME)
    if(NAME STREQUAL locked AND NOT OS STREQUAL linux)
      continue() # it is about something that only Linux has
    endif()
    add_test(NAME ${VERSION}/${NAME} COMMAND runner program $<TARGET_FILE:minibun> ${ONE_BUN} ${PROGRAM})
    add_test(NAME ${VERSION}/${NAME}-eager
             COMMAND runner program $<TARGET_FILE:minibun-eager> ${ONE_BUN} ${PROGRAM})
  endforeach()
endforeach()

# ---- Lint: cmake --build build --target lint (or format, which fixes the layout)
find_program(CLANG_TIDY clang-tidy)
find_program(CLANG_FORMAT clang-format)
if(CLANG_TIDY AND CLANG_FORMAT)
  set(SOURCES ${RUNTIME_SOURCES} ${PATCHER_SOURCES} tests/runner.cpp)
  file(GLOB_RECURSE HEADERS CONFIGURE_DEPENDS src/*.h src/*.hpp)
  add_custom_target(format COMMAND ${CLANG_FORMAT} -i ${SOURCES} ${HEADERS} WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  set(LINT ${CMAKE_COMMAND} -E chdir ${CMAKE_CURRENT_SOURCE_DIR})
  add_custom_target(lint COMMAND ${LINT} ${CLANG_FORMAT} --dry-run -Werror ${SOURCES} ${HEADERS})
  foreach(SOURCE IN LISTS SOURCES)
    cmake_path(GET SOURCE STEM NAME)
    # The runtime is C, and has no other place for its state than static variables.
    set(CHECKS "")
    if(SOURCE MATCHES "\\.c$")
      set(CHECKS --checks=-cppcoreguidelines-avoid-non-const-global-variables)
    endif()
    add_custom_target(lint-${NAME}
                      COMMAND ${LINT} ${CLANG_TIDY} --quiet ${CHECKS} -p ${CMAKE_CURRENT_BINARY_DIR} ${SOURCE})
    add_dependencies(lint lint-${NAME})
  endforeach()
  add_dependencies(lint minibun)
endif()
