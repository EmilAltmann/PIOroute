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

include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

project(pio_cube_test C CXX ASM)

pico_sdk_init()

# ============================================================
# Testmodus
# ============================================================
#
# Drei Modi, ausgewaehlt fuer ALLE drei Firmwares gemeinsam -- und
# das ist keine Bequemlichkeit: Quelle, Transit und Senke leiten den
# Zeitplan unabhaengig voneinander aus derselben Tabelle ab. Liefe
# einer im anderen Modus, saehe niemand einen Fehler, sondern nur
# unerklaerliche Leere.
#
#   Standard          Einzelpfad-Benchmark (common/bench.h)
#   CUBE_WORKLOAD=ON  Lastbetrieb Anfrage -> Antwort (common/workload.h)
#   CUBE_NODETEST=... Knotentest (common/nodetest.h), hat Vorrang
#
# Jede Firmware hat je Modus eine Datei modus_<modus>.c; gebunden
# wird nur die des gewaehlten Modus (cube_firmware() unten). Alle
# drei teilen sich die Uhr und die Slots aus common/slot.h.

# Lastbetrieb: Anfragen der Quelle, Antworten aller Knoten an die
# Senke.
option(CUBE_WORKLOAD "Lastbetrieb Anfrage -> Antwort" OFF)
set(CUBE_WL_ROT 0 CACHE STRING "Lastbetrieb: Dimensionen um 0..3 rotieren (Symmetrietest)")
set(CUBE_WL_TARGETS 0x7FFE CACHE STRING "Lastbetrieb: Ziele als Bitmaske ueber die Adresse")
option(CUBE_WL_ECUBE_ONLY "Lastbetrieb: nur e-cube" OFF)
option(CUBE_WL_BALANCED_ONLY "Lastbetrieb: nur ausgeglichene Tabelle" OFF)

# Knotentest: alle Eingaenge eines einzelnen Knotens von der Quelle
# befeuern, teils lokal zustellen, teils weiterreichen, dazu
# einspeisen. Wert = Adresse des Pruefling, binaer ("1110"), oder
# "alle" fuer alle vierzehn nacheinander. Leer = aus.
set(CUBE_NODETEST "" CACHE STRING "Knotentest: Adresse (z.B. 1110), alle, oder leer")

if(CUBE_NODETEST STREQUAL "alle")
    set(CUBE_NT_DUT 0)
elseif(CUBE_NODETEST MATCHES "^[01][01][01][01]$")
    set(CUBE_NT_DUT 0)
    foreach(i RANGE 0 3)
        string(SUBSTRING "${CUBE_NODETEST}" ${i} 1 bit)
        math(EXPR CUBE_NT_DUT "${CUBE_NT_DUT} * 2 + ${bit}")
    endforeach()
    if(CUBE_NT_DUT EQUAL 0 OR CUBE_NT_DUT EQUAL 15)
        message(FATAL_ERROR "Knotentest: 0000 und 1111 sind keine Transitknoten")
    endif()
elseif(NOT CUBE_NODETEST STREQUAL "")
    message(FATAL_ERROR "CUBE_NODETEST: Adresse wie 1110, 'alle' oder leer")
endif()

# ============================================================
# Wohin die Debug-Ausgabe geht
# ============================================================
#
# USB ist bequem, skaliert aber nicht: Sechzehn Boards heissen
# sechzehn USB-Geraete, sechzehn tio-Sitzungen und einen Hub, der
# das aushalten muss.
#
# UART auf GP0/GP1 kostet dagegen zwei Adern je Board und laesst
# sich von einem Sammler-Pico einlesen. Beides gleichzeitig geht
# auch -- dann kostet jedes printf allerdings beide Wege.
#
# Die Baudrate ist bewusst hoch. Bei 115200 dauert ein Bericht aus
# acht Zeilen rund 56 ms, und weil printf blockiert, stuende der
# Knoten so lange still. Das ist keine Kosmetik: An 0111 ist die
# CPU bereits der Engpass fuer die lokale Zustellung, ein solcher
# Aussetzer bremst ueber die Flusskontrolle den ganzen Wuerfel.
# Bei 1 MBaud bleiben rund 7 ms.
option(CUBE_LOG_USB  "Debug-Ausgabe ueber USB-CDC"  ON)
option(CUBE_LOG_UART "Debug-Ausgabe ueber UART0 (GP0/GP1)" ON)
set(CUBE_LOG_BAUD 1000000 CACHE STRING "Baudrate der UART-Ausgabe")

if(NOT CUBE_NODETEST STREQUAL "")
    set(CUBE_MODUS nodetest)
elseif(CUBE_WORKLOAD)
    set(CUBE_MODUS workload)
else()
    set(CUBE_MODUS bench)
endif()
message(STATUS "Testmodus: ${CUBE_MODUS}")

# ------------------------------------------------------------
# Kennung der Firmware: Commit und Testmodus-Optionen
# ------------------------------------------------------------
#
# Jede Firmware schreibt sie als Zeile "VERSION ..." in ihr Protokoll.
# Damit laesst sich jede Messung einem Stand des Codes zuordnen, und
# die Werkzeuge merken, wenn nicht alle Boards dasselbe tragen.
# "-dirty" heisst: gebaut mit uncommitteten Aenderungen.
find_package(Git QUIET)
set(CUBE_COMMIT "unbekannt")
if(GIT_FOUND AND EXISTS "${CMAKE_SOURCE_DIR}/.git")
    execute_process(
        COMMAND ${GIT_EXECUTABLE} describe --always --dirty --abbrev=7
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE CUBE_COMMIT
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    # Nach jedem Commit, Zweigwechsel oder git add neu konfigurieren,
    # damit die Kennung nie veraltet.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/.git/HEAD"
        "${CMAKE_SOURCE_DIR}/.git/index")
    if(EXISTS "${CMAKE_SOURCE_DIR}/.git/logs/HEAD")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${CMAKE_SOURCE_DIR}/.git/logs/HEAD")
    endif()
endif()

if(CUBE_MODUS STREQUAL "nodetest")
    set(CUBE_BUILD_INFO "modus=nodetest dut=${CUBE_NODETEST}")
elseif(CUBE_MODUS STREQUAL "workload")
    if(CUBE_WL_ECUBE_ONLY)
        set(_route e-cube)
    elseif(CUBE_WL_BALANCED_ONLY)
        set(_route ausgeglichen)
    else()
        set(_route beide)
    endif()
    set(CUBE_BUILD_INFO
        "modus=workload ziele=${CUBE_WL_TARGETS} route=${_route} rot=${CUBE_WL_ROT}")
else()
    set(CUBE_BUILD_INFO "modus=bench")
endif()
message(STATUS "Firmware-Kennung: commit=${CUBE_COMMIT} ${CUBE_BUILD_INFO}")

# Gemeinsamer Rahmen jeder Firmware: Modusdatei, gemeinsame Header,
# Parameter des Modus und die Debug-Ausgabe.
function(cube_firmware target)
    target_sources(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/modus_${CUBE_MODUS}.c)

    target_include_directories(${target} PRIVATE
        ${CMAKE_SOURCE_DIR}/common)

    target_compile_definitions(${target} PRIVATE
        CUBE_COMMIT="${CUBE_COMMIT}"
        CUBE_BUILD_INFO="${CUBE_BUILD_INFO}")

    if(CUBE_MODUS STREQUAL "nodetest")
        target_compile_definitions(${target} PRIVATE NT_DUT=${CUBE_NT_DUT}u)
    elseif(CUBE_MODUS STREQUAL "workload")
        target_compile_definitions(${target} PRIVATE
            WL_ROT=${CUBE_WL_ROT}u WL_TARGET_MASK=${CUBE_WL_TARGETS}u)
        if(CUBE_WL_ECUBE_ONLY)
            target_compile_definitions(${target} PRIVATE WL_ECUBE_ONLY=1)
        endif()
        if(CUBE_WL_BALANCED_ONLY)
            target_compile_definitions(${target} PRIVATE WL_BALANCED_ONLY=1)
        endif()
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