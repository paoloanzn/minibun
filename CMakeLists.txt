cmake_minimum_required(VERSION 3.25)
project(minibun LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
  message(FATAL_ERROR "minibun works on x64 Linux only")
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
set(STRICT_CXX ${STRICT} -Wpedantic -Wold-style-cast -Wnon-virtual-dtor -Woverloaded-virtual)

# ---- The runtime: one position-independent block without libc, relocations or writable data.
set(LAYOUT ${CMAKE_CURRENT_BINARY_DIR}/runtime.ld)
file(CONFIGURE OUTPUT ${LAYOUT} @ONLY CONTENT [[
SECTIONS {
  . = 0;
  .image : { *(.head) *(.text .text.*) *(.rodata .rodata.*) slim_image_end = .; }
  .writable : { *(.data .data.* .bss .bss.* .got .got.plt) }
  ASSERT(SIZEOF(.writable) == 0, "the runtime must not have writable globals")
  /DISCARD/ : { *(*) }
}
]])
set(FREESTANDING -O2 -ffreestanding -fPIE -mgeneral-regs-only -fno-stack-protector -fcf-protection=none
                 -fno-asynchronous-unwind-tables)

# ---- The patcher, which contains the runtime. ${PATCHER} is its name, the rest are definitions for the runtime.
function(add_patcher PATCHER)
  set(RUNTIME ${PATCHER}-runtime)
  set(IMAGE ${CMAKE_CURRENT_BINARY_DIR}/${RUNTIME}.bin)
  add_executable(${RUNTIME} src/runtime.c)
  target_compile_options(${RUNTIME} PRIVATE ${STRICT_C} ${FREESTANDING})
  target_compile_definitions(${RUNTIME} PRIVATE ${ARGN})
  target_link_options(${RUNTIME} PRIVATE -nostdlib -static -Wl,--build-id=none,--no-warn-rwx-segments -T ${LAYOUT})
  set_target_properties(${RUNTIME} PROPERTIES LINK_DEPENDS ${LAYOUT})
  add_custom_command(OUTPUT ${IMAGE} DEPENDS ${RUNTIME}
                     COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:${RUNTIME}> ${IMAGE})
  add_executable(${PATCHER} src/patcher.cpp)
  target_compile_options(${PATCHER} PRIVATE ${STRICT_CXX})
  target_compile_definitions(${PATCHER} PRIVATE RUNTIME_IMAGE="${IMAGE}")
  set_property(SOURCE src/patcher.cpp APPEND PROPERTY OBJECT_DEPENDS ${IMAGE})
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
add_library(compressor OBJECT src/runtime.c)
target_compile_options(compressor PRIVATE ${STRICT_C} ${FREESTANDING})
target_compile_definitions(compressor PRIVATE MINIBUN_TEST)
add_executable(runner tests/runner.cpp $<TARGET_OBJECTS:compressor>)
target_compile_options(runner PRIVATE ${STRICT_CXX})

add_test(NAME compressor COMMAND runner compressor)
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
    add_test(NAME ${VERSION}/${NAME} COMMAND runner program $<TARGET_FILE:minibun> ${ONE_BUN} ${PROGRAM})
    add_test(NAME ${VERSION}/${NAME}-eager
             COMMAND runner program $<TARGET_FILE:minibun-eager> ${ONE_BUN} ${PROGRAM})
  endforeach()
endforeach()

# ---- Lint: cmake --build build --target lint (or format, which fixes the layout)
find_program(CLANG_TIDY clang-tidy)
find_program(CLANG_FORMAT clang-format)
if(CLANG_TIDY AND CLANG_FORMAT)
  set(SOURCES src/runtime.c src/patcher.cpp tests/runner.cpp)
  add_custom_target(format COMMAND ${CLANG_FORMAT} -i ${SOURCES} WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  set(LINT ${CMAKE_COMMAND} -E chdir ${CMAKE_CURRENT_SOURCE_DIR})
  add_custom_target(lint COMMAND ${LINT} ${CLANG_FORMAT} --dry-run -Werror ${SOURCES})
  foreach(SOURCE IN LISTS SOURCES)
    cmake_path(GET SOURCE STEM NAME)
    add_custom_target(lint-${NAME} COMMAND ${LINT} ${CLANG_TIDY} --quiet -p ${CMAKE_CURRENT_BINARY_DIR} ${SOURCE})
    add_dependencies(lint lint-${NAME})
  endforeach()
  add_dependencies(lint minibun)
endif()
