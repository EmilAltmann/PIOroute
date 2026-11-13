add_executable(cube_sink
    main.c
)

target_compile_definitions(cube_sink PRIVATE
    USBD_PRODUCT="Cube Sink 1111"
)

if(CUBE_NET STREQUAL "pio")
    pico_generate_pio_header(cube_sink
        ${CMAKE_SOURCE_DIR}/common/link_rx.pio
    )
elseif(CUBE_NET_BASE STREQUAL "spi")
    pico_generate_pio_header(cube_sink
        ${CMAKE_SOURCE_DIR}/common/spi_link.pio
    )
endif()

target_link_libraries(cube_sink
    pico_stdlib
    hardware_pio
    pico_multicore
)

cube_firmware(cube_sink sink)

pico_add_extra_outputs(cube_sink)
