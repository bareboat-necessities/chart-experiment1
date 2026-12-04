# Convert glslc's little-endian SPIR-V words to a native, aligned uint32_t array.
file(READ "${INPUT}" binary HEX)
string(LENGTH "${binary}" length)
math(EXPR remainder "${length} % 8")
if(length LESS 40 OR NOT remainder EQUAL 0 OR NOT binary MATCHES "^03022307")
    message(FATAL_ERROR "Invalid SPIR-V file: ${INPUT}")
endif()
string(REGEX REPLACE
    "([0-9a-f][0-9a-f])([0-9a-f][0-9a-f])([0-9a-f][0-9a-f])([0-9a-f][0-9a-f])"
    "    0x\\4\\3\\2\\1,\n" words "${binary}")
file(WRITE "${OUTPUT}"
    "#pragma once\n#include <cstdint>\nnamespace harbor::shaders {\n"
    "inline constexpr std::uint32_t ${NAME}[] = {\n${words}};\n}\n")
