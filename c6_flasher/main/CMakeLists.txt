# Образ прошивки C6 хранится в единственном экземпляре — tools/ основного
# проекта. На этапе конфигурирования копируем его в компонент и вшиваем
# через EMBED_FILES. configure_file(COPYONLY) перезапишет файл только если
# исходник изменился, и заодно добавит его в зависимости ре-конфигурации.
#
# Важно: CMAKE_SOURCE_DIR в IDF на этапе анализа зависимостей указывает в
# build/, поэтому ориентируемся на CMAKE_CURRENT_LIST_DIR (всегда = main/).
get_filename_component(FW_BIN_SRC
    "${CMAKE_CURRENT_LIST_DIR}/../../tools/network_adapter_esp32c6.bin" ABSOLUTE)
set(FW_BIN_DST "${CMAKE_CURRENT_LIST_DIR}/network_adapter_esp32c6.bin")

if(NOT EXISTS ${FW_BIN_SRC})
    message(FATAL_ERROR
        "Не найден образ прошивки C6: ${FW_BIN_SRC}. "
        "Ожидается, что c6_flasher лежит внутри audio_dac_p4 рядом с tools/")
endif()

configure_file(${FW_BIN_SRC} ${FW_BIN_DST} COPYONLY)

idf_component_register(SRCS "c6_flasher.c"
                       INCLUDE_DIRS "."
                       EMBED_FILES "network_adapter_esp32c6.bin")
                       