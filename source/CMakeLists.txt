add_executable(cube_source
    main.c
)

target_compile_definitions(cube_source PRIVATE
    USBD_PRODUCT="Cube Source 0000"
)

pico_generate_pio_header(cube_source
    ${CMAKE_CURRENT_LIST_DIR}/../common/link_tx.pio
)

target_include_directories(cube_source PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../common
)

target_link_libraries(cube_source
    pico_stdlib
    hardware_pio
    pico_multicore
)

cube_stdio(cube_source)

pico_add_extra_outputs(cube_source)
