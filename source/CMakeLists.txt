add_executable(cube_source
    main.c
    source_hw.c
)

target_compile_definitions(cube_source PRIVATE
    USBD_PRODUCT="Cube Source 0000"
)

pico_generate_pio_header(cube_source
    ${CMAKE_SOURCE_DIR}/common/link_tx.pio
)

target_link_libraries(cube_source
    pico_stdlib
    hardware_pio
    pico_multicore
)

cube_firmware(cube_source)

pico_add_extra_outputs(cube_source)
