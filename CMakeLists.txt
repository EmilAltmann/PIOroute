# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.3.0)
set(toolchainVersion 15_2_Rel1)
set(picotoolVersion 2.3.0)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
set(PICO_BOARD pico CACHE STRING "Board type")

cmake_minimum_required(VERSION 3.13)

# The SDK: from the Pico extension block above, otherwise from the
# environment variable PICO_SDK_PATH.
if(NOT PICO_SDK_PATH AND DEFINED ENV{PICO_SDK_PATH})
    set(PICO_SDK_PATH $ENV{PICO_SDK_PATH})
endif()
if(NOT PICO_SDK_PATH)
    message(FATAL_ERROR "Pico SDK not found: install it with the Pico "
                        "extension for VS Code or set PICO_SDK_PATH")
endif()
include(${PICO_SDK_PATH}/external/pico_sdk_import.cmake)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

project(pio_cube_test C CXX ASM)

pico_sdk_init()

# ============================================================
# Test mode
# ============================================================
#
# Three modes, selected for ALL three firmwares together -- and that
# is not a convenience: source, transit and sink derive the schedule
# independently from the same table. If one ran in another mode,
# nobody would see an error, only inexplicable emptiness.
#
#   default           single-path benchmark (common/bench.h)
#   CUBE_WORKLOAD=ON  workload request -> response (common/workload.h)
#   CUBE_NODETEST=... node test (common/nodetest.h), takes precedence
#
# Every firmware has one file mode_<mode>.c per mode; only the one of
# the selected mode is linked (cube_firmware() below). All three share
# the clock and the slots from common/slot.h.

# Workload: requests from the source, responses from all nodes to the
# sink.
option(CUBE_WORKLOAD "Workload request -> response" OFF)
set(CUBE_WL_ROT 0 CACHE STRING "Workload: rotate the dimensions by 0..3 (symmetry test)")
set(CUBE_WL_TARGETS 0x7FFE CACHE STRING "Workload: targets as a bit mask over the address")
option(CUBE_WL_ECUBE_ONLY "Workload: e-cube only" OFF)
option(CUBE_WL_BALANCED_ONLY "Workload: balanced table only" OFF)
option(CUBE_WL_CURVE "Workload: fine level plan for load curves (common/workload.h)" OFF)

# Node test: fire at all inputs of a single node from the source,
# deliver part of it locally, forward the rest, and inject as well.
# Value = address of the DUT in binary ("1110"), or "all" for all
# fourteen one after the other. Empty = off.
set(CUBE_NODETEST "" CACHE STRING "Node test: address (e.g. 1110), all, or empty")

if(CUBE_NODETEST STREQUAL "all")
    set(CUBE_NT_DUT 0)
elseif(CUBE_NODETEST MATCHES "^[01][01][01][01]$")
    set(CUBE_NT_DUT 0)
    foreach(i RANGE 0 3)
        string(SUBSTRING "${CUBE_NODETEST}" ${i} 1 bit)
        math(EXPR CUBE_NT_DUT "${CUBE_NT_DUT} * 2 + ${bit}")
    endforeach()
    if(CUBE_NT_DUT EQUAL 0 OR CUBE_NT_DUT EQUAL 15)
        message(FATAL_ERROR "Node test: 0000 and 1111 are not transit nodes")
    endif()
elseif(NOT CUBE_NODETEST STREQUAL "")
    message(FATAL_ERROR "CUBE_NODETEST: address like 1110, 'all' or empty")
endif()

# Rearm of the state machines at every slot boundary (all modes). OFF
# rearms only at the end of the lead time after a cube reset, so that
# faults are not cleaned up at the next slot (common/slot.h).
option(CUBE_REARM "Rearm the state machines at every slot boundary" ON)

# Fault injection (workload only): one transit node gives its output
# strobe an extra pulse in the middle of every n-th slot, so that the
# receiver is one bit ahead of the sender (transit/fault.h). Value
# "node:kind:every", e.g. "0100:extra:4"; empty = off.
set(CUBE_FAULT "" CACHE STRING "Fault injection: node:extra:every (e.g. 0100:extra:4), or empty")

# CPU load meter (workload only): core 0 of every board counts the
# passes of its main loop in the send window, in a quiet window and in
# a short window with interrupts off (common/cpuload.h). Off, the loops
# are unchanged.
option(CUBE_CPULOAD "Workload: measure the CPU load of core 0" OFF)

# Cycle accounting (workload, transit nodes): every interrupt of core 0
# counted and timed with SysTick, the transport calls of the mode timed
# (common/cycles.h). Off, nothing of it is built in.
option(CUBE_CYCLES "Workload: cycle accounting of core 0 on the transit nodes" OFF)
# With it: time whole passes of the main loop by kind instead of the
# transport calls (CYCLES_PASS, transit/mode_workload.c).
option(CUBE_CYCLES_PASS "Workload: cycle accounting per pass of the main loop" OFF)

# ============================================================
# Transport layer
# ============================================================
#
# Which implementation moves the packets (common/net.h). The test
# modes do not notice the difference; they only talk to net_*().
#
#   pio   links and routing entirely in PIO (link_tx/link_rx, input
#         stages, injector, router)
#   spi   SPI mode 0 in PIO on the same wires, forwarding by the CPU
#         (common/spi_link.pio, transit/spi_master.pio), polling
#   spi-irq  the same, but the transit nodes forward in interrupt
#         handlers (NET_SPI_IRQ); source and sink as with spi
set(CUBE_NET pio CACHE STRING "Transport layer: pio, spi or spi-irq")
set_property(CACHE CUBE_NET PROPERTY STRINGS pio spi spi-irq)
if(NOT CUBE_NET MATCHES "^(pio|spi|spi-irq)$")
    message(FATAL_ERROR "CUBE_NET: pio, spi or spi-irq (got '${CUBE_NET}')")
endif()
# Files and PIO programs: spi-irq uses those of spi.
if(CUBE_NET STREQUAL "spi-irq")
    set(CUBE_NET_BASE spi)
else()
    set(CUBE_NET_BASE ${CUBE_NET})
endif()
string(TOUPPER "${CUBE_NET_BASE}" CUBE_NET_UPPER)
message(STATUS "Transport layer: ${CUBE_NET}")

# ============================================================
# Where the debug output goes
# ============================================================
#
# USB is convenient but does not scale: sixteen boards mean sixteen
# USB devices, sixteen tio sessions and a hub that has to cope with
# it.
#
# UART on GP0/GP1 on the other hand costs two wires per board and can
# be read in by a collector Pico. Both at the same time works too --
# but then every printf costs both paths.
#
# The baud rate is deliberately high. At 115200 a report of eight
# lines takes around 56 ms, and because printf blocks, the node would
# stand still for that long. That is not cosmetic: at 0111 the CPU is
# already the bottleneck for local delivery, and such a stall slows
# down the whole cube through flow control. At 1 MBaud around 7 ms
# remain.
option(CUBE_LOG_USB  "Debug output over USB CDC"  ON)
option(CUBE_LOG_UART "Debug output over UART0 (GP0/GP1)" ON)
set(CUBE_LOG_BAUD 1000000 CACHE STRING "Baud rate of the UART output")

if(NOT CUBE_NODETEST STREQUAL "")
    set(CUBE_MODE nodetest)
elseif(CUBE_WORKLOAD)
    set(CUBE_MODE workload)
else()
    set(CUBE_MODE bench)
endif()
message(STATUS "Test mode: ${CUBE_MODE}")

if(NOT CUBE_FAULT STREQUAL "")
    if(NOT CUBE_FAULT MATCHES "^([01][01][01][01]):(extra):([1-9][0-9]*)$")
        message(FATAL_ERROR "CUBE_FAULT: node:extra:every like 0100:extra:4, or empty")
    endif()
    set(_fault_node_bits "${CMAKE_MATCH_1}")
    set(CUBE_FAULT_EVERY "${CMAKE_MATCH_3}")
    set(CUBE_FAULT_NODE 0)
    foreach(i RANGE 0 3)
        string(SUBSTRING "${_fault_node_bits}" ${i} 1 bit)
        math(EXPR CUBE_FAULT_NODE "${CUBE_FAULT_NODE} * 2 + ${bit}")
    endforeach()
    if(CUBE_FAULT_NODE EQUAL 0 OR CUBE_FAULT_NODE EQUAL 15)
        message(FATAL_ERROR "CUBE_FAULT: only a transit node can inject faults")
    endif()
    if(NOT CUBE_MODE STREQUAL "workload")
        message(FATAL_ERROR "CUBE_FAULT: only in the workload (CUBE_WORKLOAD=ON)")
    endif()
    # The READY condition of fault.h ("receiver waits for a strobe")
    # describes the PIO input stage; the SPI receiver holds READY low
    # during a packet.
    if(NOT CUBE_NET STREQUAL "pio")
        message(FATAL_ERROR "CUBE_FAULT: only with CUBE_NET=pio")
    endif()
endif()

# ------------------------------------------------------------
# Firmware identification: commit and test mode options
# ------------------------------------------------------------
#
# Every firmware writes it as a line "VERSION ..." into its log. So
# every measurement can be assigned to a state of the code, and the
# tools notice when not all boards carry the same one. "-dirty" means:
# built with uncommitted changes. Tags are ignored (--exclude), so the
# identification is always the plain commit hash.
find_package(Git QUIET)
set(CUBE_COMMIT "unknown")
if(GIT_FOUND AND EXISTS "${CMAKE_SOURCE_DIR}/.git")
    execute_process(
        COMMAND ${GIT_EXECUTABLE} describe --always --dirty --abbrev=7
                --exclude=*
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE CUBE_COMMIT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    # Reconfigure after every commit, branch switch or git add, so that
    # the identification is never stale.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/.git/HEAD"
        "${CMAKE_SOURCE_DIR}/.git/index")
    if(EXISTS "${CMAKE_SOURCE_DIR}/.git/logs/HEAD")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${CMAKE_SOURCE_DIR}/.git/logs/HEAD")
    endif()
endif()

if(CUBE_MODE STREQUAL "nodetest")
    set(CUBE_BUILD_INFO "mode=nodetest dut=${CUBE_NODETEST}")
elseif(CUBE_MODE STREQUAL "workload")
    if(CUBE_WL_ECUBE_ONLY)
        set(_route e-cube)
    elseif(CUBE_WL_BALANCED_ONLY)
        set(_route balanced)
    else()
        set(_route both)
    endif()
    set(CUBE_BUILD_INFO
        "mode=workload targets=${CUBE_WL_TARGETS} route=${_route} rot=${CUBE_WL_ROT}")
else()
    set(CUBE_BUILD_INFO "mode=bench")
endif()
# Only the deviation is named: without the field the firmware rearms
# every slot, like all firmware before the option existed.
if(NOT CUBE_REARM)
    string(APPEND CUBE_BUILD_INFO " rearm=off")
endif()
if(NOT CUBE_FAULT STREQUAL "")
    string(APPEND CUBE_BUILD_INFO " fault=${CUBE_FAULT}")
endif()
# Likewise: without the field the transport is PIO, as in all firmware
# before the option existed.
if(NOT CUBE_NET STREQUAL "pio")
    string(APPEND CUBE_BUILD_INFO " net=${CUBE_NET}")
endif()
if(CUBE_WL_CURVE)
    if(NOT CUBE_MODE STREQUAL "workload")
        message(FATAL_ERROR "CUBE_WL_CURVE: only in the workload (CUBE_WORKLOAD=ON)")
    endif()
    string(APPEND CUBE_BUILD_INFO " levels=curve")
endif()
if(CUBE_CPULOAD)
    if(NOT CUBE_MODE STREQUAL "workload")
        message(FATAL_ERROR "CUBE_CPULOAD: only in the workload (CUBE_WORKLOAD=ON)")
    endif()
    string(APPEND CUBE_BUILD_INFO " cpuload=on")
endif()
if(CUBE_CYCLES)
    if(NOT CUBE_MODE STREQUAL "workload")
        message(FATAL_ERROR "CUBE_CYCLES: only in the workload (CUBE_WORKLOAD=ON)")
    endif()
    if(CUBE_CYCLES_PASS)
        string(APPEND CUBE_BUILD_INFO " cycles=pass")
    else()
        string(APPEND CUBE_BUILD_INFO " cycles=on")
    endif()
elseif(CUBE_CYCLES_PASS)
    message(FATAL_ERROR "CUBE_CYCLES_PASS: only with CUBE_CYCLES=ON")
endif()
message(STATUS "Firmware identification: commit=${CUBE_COMMIT} ${CUBE_BUILD_INFO}")

# Common frame of every firmware: mode file, transport, common headers,
# mode parameters and the debug output. The transport of a role is the
# file <prefix>_net_<CUBE_NET_BASE>.c in its directory; PIO programs it
# needs are added by the role's CMakeLists.txt.
function(cube_firmware target net_prefix)
    target_sources(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/mode_${CUBE_MODE}.c
        ${CMAKE_CURRENT_SOURCE_DIR}/${net_prefix}_net_${CUBE_NET_BASE}.c)

    target_include_directories(${target} PRIVATE
        ${CMAKE_SOURCE_DIR}/common)

    target_compile_options(${target} PRIVATE -Wall -Wextra)

    target_compile_definitions(${target} PRIVATE
        CUBE_COMMIT="${CUBE_COMMIT}"
        CUBE_BUILD_INFO="${CUBE_BUILD_INFO}"
        NET_${CUBE_NET_UPPER}=1)

    if(CUBE_NET STREQUAL "spi-irq")
        target_compile_definitions(${target} PRIVATE NET_SPI_IRQ=1)
    endif()

    if(CUBE_MODE STREQUAL "nodetest")
        target_compile_definitions(${target} PRIVATE NT_DUT=${CUBE_NT_DUT}u)
    elseif(CUBE_MODE STREQUAL "workload")
        target_compile_definitions(${target} PRIVATE
            WL_ROT=${CUBE_WL_ROT}u WL_TARGET_MASK=${CUBE_WL_TARGETS}u)
        if(CUBE_WL_ECUBE_ONLY)
            target_compile_definitions(${target} PRIVATE WL_ECUBE_ONLY=1)
        endif()
        if(CUBE_WL_BALANCED_ONLY)
            target_compile_definitions(${target} PRIVATE WL_BALANCED_ONLY=1)
        endif()
    endif()

    if(NOT CUBE_REARM)
        target_compile_definitions(${target} PRIVATE SLOT_REARM=0)
    endif()

    if(CUBE_CPULOAD)
        target_compile_definitions(${target} PRIVATE CPULOAD=1)
    endif()

    if(CUBE_WL_CURVE)
        target_compile_definitions(${target} PRIVATE WL_CURVE=1)
    endif()

    if(CUBE_CYCLES)
        target_compile_definitions(${target} PRIVATE CYCLES=1)
        if(CUBE_CYCLES_PASS)
            target_compile_definitions(${target} PRIVATE CYCLES_PASS=1)
        endif()
    endif()

    if(NOT CUBE_FAULT STREQUAL "")
        target_compile_definitions(${target} PRIVATE
            FAULT_NODE=${CUBE_FAULT_NODE}u FAULT_EVERY=${CUBE_FAULT_EVERY}u)
    endif()

    if(CUBE_LOG_USB)
        pico_enable_stdio_usb(${target} 1)
    else()
        pico_enable_stdio_usb(${target} 0)
    endif()

    if(CUBE_LOG_UART)
        pico_enable_stdio_uart(${target} 1)
        target_compile_definitions(${target} PRIVATE
            PICO_DEFAULT_UART_BAUD_RATE=${CUBE_LOG_BAUD})
    else()
        pico_enable_stdio_uart(${target} 0)
    endif()
endfunction()

add_subdirectory(source)
add_subdirectory(sink)
add_subdirectory(transit)