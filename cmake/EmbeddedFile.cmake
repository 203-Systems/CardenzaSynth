include_guard(GLOBAL)

set(CARDENZA_EMBED_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/GenerateEmbeddedFile.cmake")

# A file's bytes as a C++ array the target's sources include (`#include "<header>"`): read-only data in
# the image (flash on the device), nothing on the card or in internal flash. The header is generated in
# the build tree whenever the file changes and defines `inline constexpr unsigned char <symbol>[]` and
# `<symbol>Size` (no terminating NUL).
function(cardenza_target_embedded_file target input symbol header)
    set(embed_dir "${CMAKE_CURRENT_BINARY_DIR}/embedded")
    set(embed_header "${embed_dir}/${header}")
    add_custom_command(
        OUTPUT "${embed_header}"
        COMMAND ${CMAKE_COMMAND}
            "-DEMBED_INPUT=${input}"
            "-DEMBED_OUTPUT=${embed_header}"
            "-DEMBED_SYMBOL=${symbol}"
            -P "${CARDENZA_EMBED_SCRIPT}"
        DEPENDS "${input}" "${CARDENZA_EMBED_SCRIPT}"
        COMMENT "Embedding ${input}"
        VERBATIM
    )
    target_sources(${target} PRIVATE "${embed_header}")
    target_include_directories(${target} PRIVATE "${embed_dir}")
endfunction()

# The groovebox's first-run demo (Applications/Synth/Runtime/FirstRunDemo.cpp includes it).
function(cardenza_target_first_run_demo target root_dir)
    cardenza_target_embedded_file(${target} "${root_dir}/Applications/Synth/Demo/lofi-rain.ccproj" kFirstRunDemoProject
                                  "CardenzaFirstRunDemo.inc")
endfunction()
