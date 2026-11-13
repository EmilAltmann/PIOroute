# ONE set of sources for all fourteen transit nodes.
#
# The node address lives in the preprocessor; the firmware derives
# everything else from it -- inputs are the set bits, outputs the
# unset ones -- and patches it into the PIO program at run time.

function(add_transit_node target address product)
    add_executable(${target} main.c node_hw.c)

    target_compile_definitions(${target} PRIVATE
        USBD_PRODUCT="${product}"
        NODE_ADDRESS=${address}
    )

    if(CUBE_NET STREQUAL "pio")
        pico_generate_pio_header(${target}
            ${CMAKE_CURRENT_LIST_DIR}/cube_router.pio)
        pico_generate_pio_header(${target}
            ${CMAKE_CURRENT_LIST_DIR}/input_stage.pio)
        pico_generate_pio_header(${target}
            ${CMAKE_CURRENT_LIST_DIR}/injector.pio)
    elseif(CUBE_NET_BASE STREQUAL "spi")
        pico_generate_pio_header(${target}
            ${CMAKE_SOURCE_DIR}/common/spi_link.pio)
        pico_generate_pio_header(${target}
            ${CMAKE_CURRENT_LIST_DIR}/spi_master.pio)
    endif()

    target_link_libraries(${target} pico_stdlib hardware_pio pico_multicore)

    cube_firmware(${target} node)

    pico_add_extra_outputs(${target})
endfunction()

# Addresses 0001 .. 1110; the USB product name carries the address
# in binary, which is how the tools in tools/ recognise every board.
foreach(address RANGE 1 14)
    set(node_name "")
    foreach(bit 3 2 1 0)
        math(EXPR bit_value "(${address} >> ${bit}) & 1")
        string(APPEND node_name "${bit_value}")
    endforeach()

    add_transit_node(cube_transit_${node_name}
                     ${address} "Cube Transit ${node_name}")
endforeach()
