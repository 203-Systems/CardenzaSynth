# Script mode (cmake -P), run by cardenza_target_embedded_file (cmake/EmbeddedFile.cmake) when the file
# changes: writes EMBED_INPUT's bytes as `inline constexpr unsigned char EMBED_SYMBOL[]` and
# `EMBED_SYMBOLSize` to EMBED_OUTPUT.
if(NOT DEFINED EMBED_INPUT OR NOT DEFINED EMBED_OUTPUT OR NOT DEFINED EMBED_SYMBOL)
    message(FATAL_ERROR "EMBED_INPUT, EMBED_OUTPUT and EMBED_SYMBOL are required")
endif()

file(READ "${EMBED_INPUT}" hex HEX)
string(LENGTH "${hex}" hex_length)
math(EXPR size "${hex_length} / 2")
if(size EQUAL 0)
    message(FATAL_ERROR "${EMBED_INPUT} is empty")
endif()
# Sixteen bytes a line (CMake's regular expressions have no {n}).
string(REPEAT "[0-9a-f]" 32 line)
string(REGEX REPLACE "(${line})" "\\1\n" hex "${hex}")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
get_filename_component(input_name "${EMBED_INPUT}" NAME)
file(WRITE "${EMBED_OUTPUT}"
     "// Generated from ${input_name} by cmake/GenerateEmbeddedFile.cmake: do not edit.\n"
     "#pragma once\n#include <cstddef>\n"
     "inline constexpr unsigned char ${EMBED_SYMBOL}[] = {\n${bytes}\n};\n"
     "inline constexpr std::size_t ${EMBED_SYMBOL}Size = ${size};\n")
