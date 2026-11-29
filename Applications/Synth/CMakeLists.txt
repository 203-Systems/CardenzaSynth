add_library(CardenzaSynthApp)
cardenza_target_build_info(CardenzaSynthApp "${PROJECT_SOURCE_DIR}")
# LOFI RAIN, the project a new device opens with, read-only in the image.
include(${PROJECT_SOURCE_DIR}/cmake/EmbeddedFile.cmake)
cardenza_target_first_run_demo(CardenzaSynthApp "${PROJECT_SOURCE_DIR}")

cardenza_collect_synth_app_cpp_sources(${PROJECT_SOURCE_DIR} cardenza_synth_app_sources)
target_sources(CardenzaSynthApp PRIVATE
    ${cardenza_synth_app_sources}
)

target_include_directories(CardenzaSynthApp PUBLIC
    ${PROJECT_SOURCE_DIR}
)

target_link_libraries(CardenzaSynthApp PUBLIC
    CardenzaAppInterface
    CardenzaStorage
    CardenzaSynth
    CardenzaUI
)
