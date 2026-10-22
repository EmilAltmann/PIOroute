# EIN Quellsatz fuer alle vierzehn Transitknoten.
#
# Die Knotenadresse steckt im Praeprozessor, alles Weitere leitet die
# Firmware daraus ab -- Eingaenge sind die gesetzten Bits, Ausgaenge
# die nicht gesetzten -- und patcht es zur Laufzeit ins PIO-Programm.

function(add_transit_node target address product)
    add_executable(${target} main.c)

    target_compile_definitions(${target} PRIVATE
        USBD_PRODUCT="${product}"
        NODE_ADDRESS=${address}
    )

    pico_generate_pio_header(${target}
        ${CMAKE_CURRENT_LIST_DIR}/cube_router.pio)
    pico_generate_pio_header(${target}
        ${CMAKE_CURRENT_LIST_DIR}/input_stage.pio)
    pico_generate_pio_header(${target}
        ${CMAKE_CURRENT_LIST_DIR}/injector.pio)

    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}/../common)

    target_link_libraries(${target} pico_stdlib hardware_pio pico_multicore)

    cube_stdio(${target})

    pico_add_extra_outputs(${target})
endfunction()

# Adressen 0001 .. 1110; der USB-Produktname traegt die Adresse
# binaer, daran erkennen die Werkzeuge in tools/ jedes Board.
foreach(address RANGE 1 14)
    set(node_name "")
    foreach(bit 3 2 1 0)
        math(EXPR bit_value "(${address} >> ${bit}) & 1")
        string(APPEND node_name "${bit_value}")
    endforeach()

    add_transit_node(cube_transit_${node_name}
                     ${address} "Cube Transit ${node_name}")
endforeach()
