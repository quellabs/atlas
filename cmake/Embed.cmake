# Turns files into C arrays, so that they become part of the program.
# Usage: cmake -DOUT=FILE.c "-DFILES=a;b" -P Embed.cmake
set(text "/* Made by cmake/Embed.cmake. */\n#include \"web/files.h\"\n")
foreach(file ${FILES})
  get_filename_component(name ${file} NAME)
  string(REPLACE "." "_" name ${name})
  file(READ ${file} hex HEX)
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
  string(APPEND text "const unsigned char at_web_${name}[] = { ${bytes} };\n")
  string(APPEND text "const size_t at_web_${name}_len = sizeof at_web_${name};\n")
endforeach()
file(WRITE ${OUT} "${text}")
