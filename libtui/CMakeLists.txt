# libtui — TUI library with term / term-gfx / gpu / soft backends (spec §14).
# Required: libc, pthreads. Optional (detected): FreeType, HarfBuzz, fontconfig
# for the gpu/soft font engine; the gpu backend needs only X11 headers at build
# time (libX11, libGL and libEGL are loaded at run time).
option(LIBTUI_GPU "Build the gpu backend (OpenGL 3.3 / GLES 3 via X11+GLX or EGL)" ON)
option(LIBTUI_FREETYPE "Use FreeType/HarfBuzz/fontconfig when available" ON)

set(LIBTUI_SOURCES
    src/cell.c src/input.c src/util.c src/image.c src/term.c src/font.c src/font_data.c
    src/soft.c src/backend.c src/app.c src/widgets.c)
set(LIBTUI_DEFINES _GNU_SOURCE)
set(LIBTUI_LIBS Threads::Threads ${CMAKE_DL_LIBS} m)

if(LIBTUI_FREETYPE)
  pkg_check_modules(LIBTUI_FT IMPORTED_TARGET freetype2)
  pkg_check_modules(LIBTUI_HB IMPORTED_TARGET harfbuzz)
  pkg_check_modules(LIBTUI_FC IMPORTED_TARGET fontconfig)
  if(LIBTUI_FT_FOUND)
    list(APPEND LIBTUI_DEFINES LIBTUI_WITH_FREETYPE)
    list(APPEND LIBTUI_LIBS PkgConfig::LIBTUI_FT)
    if(LIBTUI_HB_FOUND)
      list(APPEND LIBTUI_DEFINES LIBTUI_WITH_HARFBUZZ)
      list(APPEND LIBTUI_LIBS PkgConfig::LIBTUI_HB)
    endif()
    if(LIBTUI_FC_FOUND)
      list(APPEND LIBTUI_DEFINES LIBTUI_WITH_FONTCONFIG)
      list(APPEND LIBTUI_LIBS PkgConfig::LIBTUI_FC)
    endif()
  endif()
endif()

set(LIBTUI_HAS_GPU OFF)
if(LIBTUI_GPU)
  find_path(LIBTUI_X11_INCLUDE X11/Xlib.h)
  if(LIBTUI_X11_INCLUDE)
    list(APPEND LIBTUI_SOURCES src/gpu.c)
    list(APPEND LIBTUI_DEFINES LIBTUI_WITH_GPU)
    set(LIBTUI_HAS_GPU ON)
  else()
    message(STATUS "libtui: X11 headers not found, building without the gpu backend")
  endif()
endif()
message(STATUS "libtui: gpu=${LIBTUI_HAS_GPU} freetype=${LIBTUI_FT_FOUND} harfbuzz=${LIBTUI_HB_FOUND} fontconfig=${LIBTUI_FC_FOUND}")

add_library(libtui STATIC ${LIBTUI_SOURCES})
set_target_properties(libtui PROPERTIES OUTPUT_NAME tui)
target_include_directories(libtui PUBLIC include PRIVATE src)
target_compile_definitions(libtui PRIVATE ${LIBTUI_DEFINES})
target_link_libraries(libtui PUBLIC ${LIBTUI_LIBS})
target_compile_options(libtui PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)
# The embedded font table is generated data.
set_source_files_properties(src/font_data.c PROPERTIES COMPILE_OPTIONS "-Wno-overlength-strings")

add_executable(libtui-demo tools/libtui_demo.c)
target_link_libraries(libtui-demo PRIVATE libtui)
target_compile_definitions(libtui-demo PRIVATE _GNU_SOURCE)
target_compile_options(libtui-demo PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes)

add_executable(test-libtui tests/test_libtui.c)
target_link_libraries(test-libtui PRIVATE libtui)
target_include_directories(test-libtui PRIVATE src)
target_compile_definitions(test-libtui PRIVATE ${LIBTUI_DEFINES})
target_compile_options(test-libtui PRIVATE -Wall -Wextra -Wpedantic -Wshadow -UNDEBUG)

if(ENABLE_SANITIZERS)
  foreach(target libtui libtui-demo test-libtui)
    target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
  endforeach()
  foreach(target libtui-demo test-libtui)
    target_link_options(${target} PRIVATE -fsanitize=address,undefined)
  endforeach()
  # every executable that links the instrumented library needs the runtime
  target_link_options(libtui INTERFACE -fsanitize=address,undefined)
endif()

install(TARGETS libtui ARCHIVE DESTINATION lib)
install(FILES include/libtui.h DESTINATION include)
