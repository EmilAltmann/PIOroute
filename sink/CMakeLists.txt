add_executable(cube_sink
    main.c
)

target_compile_definitions(cube_sink PRIVATE
    USBD_PRODUCT="Cube Sink 1111"
)

pico_generate_pio_header(cube_sink
    ${CMAKE_CURRENT_LIST_DIR}/../common/link_rx.pio
)

target_include_directories(cube_sink PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../common
)

target_link_libraries(cube_sink
    pico_stdlib
    hardware_pio
    pico_multicore
)

cube_stdio(cube_sink)

pico_add_extra_outputs(cube_sink)
