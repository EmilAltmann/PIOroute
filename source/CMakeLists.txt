add_executable(cube_source
    main.c
    source_hw.c
)

target_compile_definitions(cube_source PRIVATE
    USBD_PRODUCT="Cube Source 0000"
)

if(CUBE_NET STREQUAL "pio")
    pico_generate_pio_header(cube_source
        ${CMAKE_SOURCE_DIR}/common/link_tx.pio
    )
elseif(CUBE_NET_BASE STREQUAL "spi")
    pico_generate_pio_header(cube_source
        ${CMAKE_SOURCE_DIR}/common/spi_link.pio
    )
endif()

target_link_libraries(cube_source
    pico_stdlib
    hardware_pio
    pico_multicore
)

cube_firmware(cube_source source)

pico_add_extra_outputs(cube_source)
