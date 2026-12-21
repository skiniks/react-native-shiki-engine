cmake_minimum_required(VERSION 3.16)
project(OnigurumaPrebuilt C)

set(ONIGURUMA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../packages/react-native-shiki-engine/third_party/oniguruma")

set(UNUSED_SOURCES
  reggnu
  iso8859_1 iso8859_2 iso8859_3 iso8859_4 iso8859_5 iso8859_6 iso8859_7 iso8859_8 iso8859_9
  iso8859_10 iso8859_11 iso8859_13 iso8859_14 iso8859_15 iso8859_16
  utf16_be utf16_le utf32_be utf32_le
  euc_jp euc_jp_prop sjis sjis_prop euc_tw euc_kr big5 gb18030 koi8_r cp1251
)

option(BUILD_TEST "" OFF)
option(INSTALL_DOCUMENTATION "" OFF)
option(INSTALL_EXAMPLES "" OFF)
add_subdirectory("${ONIGURUMA_DIR}" oniguruma EXCLUDE_FROM_ALL)

get_target_property(ONIG_SOURCES onig SOURCES)
foreach(name IN LISTS UNUSED_SOURCES)
  list(FILTER ONIG_SOURCES EXCLUDE REGEX "(^|/)${name}\\.c$")
endforeach()
list(TRANSFORM ONIG_SOURCES PREPEND "${ONIGURUMA_DIR}/" REGEX "^[^/]")

if(ANDROID)
  add_library(onig_prebuilt SHARED ${ONIG_SOURCES})
  # Android 15 devices can use 16 KB memory pages.
  target_link_options(onig_prebuilt PRIVATE -s -Wl,--no-undefined -Wl,-z,max-page-size=16384)
else()
  add_library(onig_prebuilt STATIC ${ONIG_SOURCES})
endif()

target_include_directories(onig_prebuilt PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}/oniguruma"
  "${ONIGURUMA_DIR}/src"
)
target_compile_definitions(onig_prebuilt PRIVATE HAVE_CONFIG_H)
target_compile_options(onig_prebuilt PRIVATE -O2)
set_target_properties(onig_prebuilt PROPERTIES OUTPUT_NAME onig POSITION_INDEPENDENT_CODE ON)
