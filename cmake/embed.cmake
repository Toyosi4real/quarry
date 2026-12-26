# Turns the console's files into a C++ source file of byte arrays.
# Run as: cmake -DOUT=<file.cpp> -DUI=<ui dir> -P embed.cmake
function(embed name path accessor)
  file(READ "${path}" hex HEX)
  string(LENGTH "${hex}" hexlen)
  math(EXPR size "${hexlen} / 2")
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
  file(APPEND "${OUT}" "static const unsigned char ${name}[] = {${bytes}0x00};\n")
  file(APPEND "${OUT}" "Asset ${accessor}() { return {${name}, ${size}}; }\n")
endfunction()

file(WRITE "${OUT}" "// Generated from ui/ by cmake/embed.cmake. Do not edit.\n#include \"server.hpp\"\nnamespace quarry {\n")
embed(kIndexHtml "${UI}/index.html" uiIndexHtml)
embed(kAppJs "${UI}/app.js" uiAppJs)
embed(kStyleCss "${UI}/style.css" uiStyleCss)
file(APPEND "${OUT}" "}  // namespace quarry\n")
