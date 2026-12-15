# Turns a text file into C++ string literals for an array initializer (`static const char* const parts[] = { #include ... };`),
# in chunks, because MSVC limits a single string literal. Used for the Mac helper of `wsm dev` (src/wsm-guest/dev/wsm-dev.mjs).
#   cmake -DIN=<file> -DOUT=<file.inc> -P embed_text.cmake
# The input must not contain the delimiter )WSMDEV" (checked).
file(READ "${IN}" content)
string(FIND "${content}" ")WSMDEV\"" bad)
if(NOT bad EQUAL -1)
    message(FATAL_ERROR "${IN} contains the raw-string delimiter )WSMDEV\"")
endif()
string(LENGTH "${content}" n)
set(out "// Generated from ${IN} by embed_text.cmake. Do not edit.\n")
set(i 0)
while(i LESS n)
    string(SUBSTRING "${content}" ${i} 8000 chunk)
    string(APPEND out "R\"WSMDEV(${chunk})WSMDEV\",\n")
    math(EXPR i "${i} + 8000")
endwhile()
file(WRITE "${OUT}.tmp" "${out}")
file(COPY_FILE "${OUT}.tmp" "${OUT}" ONLY_IF_DIFFERENT)
file(REMOVE "${OUT}.tmp")
