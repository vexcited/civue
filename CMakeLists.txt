cmake_minimum_required(VERSION 3.29)

if(CMAKE_SCRIPT_MODE_FILE)
  include(${CIVUE_ICONS_CONFIG})

  # writes a file only when it changes, so nothing rebuilds for nothing.
  function(civue__write path content)
    if(EXISTS ${path})
      file(READ ${path} was)
      if(was STREQUAL content)
        return()
      endif()
    endif()
    file(WRITE ${path} "${content}")
  endfunction()

  # downloads `url`, the icons named `what`, to `path` and sets `result` to
  # 0, or to what went wrong: the http status iconify answered, or curl's
  # message. a busy or failing api, 429 or a status of 500 and over, and a
  # dropped connection are tried again after a pause that doubles, or after
  # what retry-after asks.
  function(civue__download url what path result)
    set(pause 2)
    foreach(attempt RANGE 1 5)
      file(DOWNLOAD ${url} ${path}.part STATUS status LOG log TIMEOUT 30
        TLS_VERIFY ON)
      list(GET status 0 code)
      list(GET status 1 why)
      if(code EQUAL 0)
        file(RENAME ${path}.part ${path})
        set(${result} 0 PARENT_SCOPE)
        return()
      endif()
      file(REMOVE ${path}.part)

      # curl's log holds every response, the last one counts.
      set(http 0)
      string(REGEX MATCHALL "HTTP/[0-9.]+ [0-9]+" answers "${log}")
      if(answers)
        list(GET answers -1 answer)
        string(REGEX REPLACE ".* " "" http "${answer}")
      endif()

      # 6 and 7 are a name or a host curl could not reach, 28 a timeout, 52
      # and 56 a connection that dropped.
      if(NOT (http EQUAL 429 OR http GREATER_EQUAL 500 OR code EQUAL 6 OR
              code EQUAL 7 OR code EQUAL 28 OR code EQUAL 52 OR
              code EQUAL 56) OR attempt EQUAL 5)
        break()
      endif()

      set(wait ${pause})
      if(log MATCHES "[Rr]etry-[Aa]fter:[ \t]*([0-9]+)")
        set(wait ${CMAKE_MATCH_1})
        if(wait GREATER 60)
          set(wait 60)
        endif()
      endif()
      if(http GREATER 0)
        set(why "iconify answered ${http}")
      endif()
      message(STATUS "civue: fetching ${what}: ${why}, trying again in "
        "${wait} seconds")
      execute_process(COMMAND ${CMAKE_COMMAND} -E sleep ${wait})
      math(EXPR pause "${pause} * 2")
    endforeach()

    if(http GREATER 0)
      set(${result} "iconify answered ${http}" PARENT_SCOPE)
    else()
      set(${result} "${why}" PARENT_SCOPE)
    endif()
  endfunction()

  # fetches the svg of one icon into the cache, for what its set's json
  # cannot give whole.
  function(civue__fetch_one set icon)
    set(cached ${cache}/${set}/${icon}.svg)
    civue__download(${api}/${set}/${icon}.svg ${set}:${icon} ${cached} result)
    if(result MATCHES "answered 404$")
      message(FATAL_ERROR "civue: iconify has no icon ${set}:${icon}")
    elseif(NOT result STREQUAL "0")
      message(FATAL_ERROR "civue: fetching ${set}:${icon} failed: ${result}")
    endif()
  endfunction()

  # fetches the icons of `set` missing from the cache through the set's json,
  # many in one request, and writes each as the svg iconify would serve: a
  # build that names many new icons sends a few requests, not one each, and
  # stays under iconify's rate limit.
  function(civue__fetch_set set icons)
    file(MAKE_DIRECTORY ${cache}/${set})
    # one build at a time fetches into a set, another may have fetched these
    # icons meanwhile.
    file(LOCK ${cache}/${set} DIRECTORY)
    set(missing)
    foreach(icon ${icons})
      if(NOT EXISTS ${cache}/${set}/${icon}.svg)
        list(APPEND missing ${icon})
      endif()
    endforeach()

    # a query of 1500 characters at most, far under what servers take.
    set(batches)
    set(batch "")
    foreach(icon ${missing})
      string(LENGTH "${batch},${icon}" length)
      if(batch AND length GREATER 1500)
        list(APPEND batches "${batch}")
        set(batch "")
      endif()
      if(batch)
        string(APPEND batch ",${icon}")
      else()
        set(batch "${icon}")
      endif()
    endforeach()
    if(batch)
      list(APPEND batches "${batch}")
    endif()

    set(json ${cache}/${set}/.batch.json)
    foreach(batch ${batches})
      civue__download("${api}/${set}.json?icons=${batch}" "the icons of ${set}"
        ${json} result)
      if(result MATCHES "answered 404$")
        message(FATAL_ERROR "civue: iconify has no icon set ${set}")
      elseif(NOT result STREQUAL "0")
        message(FATAL_ERROR
          "civue: fetching the icons of ${set} failed: ${result}")
      endif()
      file(READ ${json} data)
      file(REMOVE ${json})

      string(JSON lost ERROR_VARIABLE none GET "${data}" not_found)
      if(NOT none)
        string(JSON first GET "${lost}" 0)
        message(FATAL_ERROR "civue: iconify has no icon ${set}:${first}")
      endif()

      # iconify's defaults, then the set's.
      foreach(key left top width height)
        set(base_${key} 0)
        if(key MATCHES "width|height")
          set(base_${key} 16)
        endif()
        string(JSON value ERROR_VARIABLE none GET "${data}" ${key})
        if(NOT none)
          set(base_${key} ${value})
        endif()
      endforeach()

      string(REPLACE "," ";" wanted "${batch}")
      foreach(icon ${wanted})
        # an alias names its parent and may change its size, its parent may
        # be an alias too. what is nearest the icon wins, the set's values
        # last. a rotation or a flip is left to the svg iconify draws. json
        # stays out of lists, a body may hold semicolons.
        foreach(key left top width height)
          unset(${key})
        endforeach()
        set(turned false)
        set(source ${icon})
        set(root "")
        foreach(depth RANGE 8)
          string(JSON entry ERROR_VARIABLE none GET "${data}" icons ${source})
          if(none)
            string(JSON entry ERROR_VARIABLE none GET "${data}" aliases
              ${source})
            if(none)
              message(FATAL_ERROR "civue: iconify has no icon ${set}:${icon}")
            endif()
          else()
            set(root "${entry}")
          endif()

          foreach(key left top width height)
            string(JSON value ERROR_VARIABLE none GET "${entry}" ${key})
            if(NOT none AND NOT DEFINED ${key})
              set(${key} ${value})
            endif()
          endforeach()
          foreach(key rotate hFlip vFlip)
            string(JSON value ERROR_VARIABLE none GET "${entry}" ${key})
            if(NOT none AND value)
              set(turned true)
            endif()
          endforeach()

          if(root)
            break()
          endif()
          string(JSON source GET "${entry}" parent)
        endforeach()
        foreach(key left top width height)
          if(NOT DEFINED ${key})
            set(${key} ${base_${key}})
          endif()
        endforeach()

        if(turned)
          civue__fetch_one(${set} ${icon})
          continue()
        endif()

        string(JSON body GET "${root}" body)
        set(cached ${cache}/${set}/${icon}.svg)
        file(WRITE ${cached}.part "<svg xmlns=\"http://www.w3.org/2000/svg\" \
width=\"1em\" height=\"1em\" viewBox=\"${left} ${top} ${width} ${height}\">\
${body}</svg>")
        file(RENAME ${cached}.part ${cached})
      endforeach()
    endforeach()
    file(LOCK ${cache}/${set} DIRECTORY RELEASE)
  endfunction()

  set(space "[ \t\r\n]*")
  set(word "[A-Za-z0-9_]+")
  set(names ${extra})
  foreach(source ${sources})
    file(READ ${source} code)
    # literals and comments are read whole, whichever starts first: a comment
    # goes and a literal is emptied, so that neither hides an icon nor names
    # one.
    set(text "\"([^\"\\\n]|\\\\.)*\"")
    set(char "'([^'\\\n]|\\\\.)*'")
    set(comment "/\\*([^*]|\\*+[^*/])*\\*+/|//[^\n]*")
    set(rest "${code}")
    set(code "")
    while(rest MATCHES "${text}|${char}|${comment}")
      set(found "${CMAKE_MATCH_0}")
      string(FIND "${rest}" "${found}" at)
      string(LENGTH "${found}" length)
      string(SUBSTRING "${rest}" 0 ${at} before)
      math(EXPR after "${at} + ${length}")
      string(SUBSTRING "${rest}" ${after} -1 rest)
      string(APPEND code "${before}")
      if(found MATCHES "^/")
        string(APPEND code " ")
      else()
        string(APPEND code "\"\"")
      endif()
    endwhile()
    string(APPEND code "${rest}")
    string(REGEX MATCHALL
      "(^|[^A-Za-z0-9_])(icon|CIVUE_ICON)${space}\\(${space}${word}${space},${space}${word}"
      uses "${code}")
    foreach(use ${uses})
      string(REGEX REPLACE ".*\\(${space}(${word})${space},${space}(${word})$"
        "\\1:\\2" name "${use}")
      string(REPLACE "_" "-" name "${name}")
      list(APPEND names ${name})
    endforeach()
  endforeach()
  list(REMOVE_DUPLICATES names)
  list(SORT names)

  # the icons of iconify's api the cache lacks, gathered by set and fetched
  # a set at a time.
  set(fetched)
  foreach(name ${names})
    string(REPLACE ":" ";" parts "${name}")
    list(GET parts 0 set)
    list(GET parts 1 icon)
    if(collections MATCHES "(^|;)${set}=" OR
       EXISTS ${cache}/${set}/${icon}.svg)
      continue()
    endif()
    list(APPEND fetched ${set})
    list(APPEND missing_${set} ${icon})
  endforeach()
  list(REMOVE_DUPLICATES fetched)
  foreach(set ${fetched})
    civue__fetch_set(${set} "${missing_${set}}")
  endforeach()

  set(defines "")
  set(arrays "")
  set(entries "")
  set(count 0)
  foreach(name ${names})
    string(REPLACE ":" ";" parts "${name}")
    list(GET parts 0 set)
    list(GET parts 1 icon)

    set(dir "")
    foreach(pair ${collections})
      string(FIND "${pair}" "=" eq)
      string(SUBSTRING "${pair}" 0 ${eq} owner)
      if(owner STREQUAL set)
        math(EXPR from "${eq} + 1")
        string(SUBSTRING "${pair}" ${from} -1 dir)
      endif()
    endforeach()

    if(dir)
      if(NOT EXISTS ${dir}/${icon}.svg)
        message(FATAL_ERROR "civue: no ${icon}.svg in ${dir} for ${name}")
      endif()
      file(READ ${dir}/${icon}.svg svg)
    else()
      set(cached ${cache}/${set}/${icon}.svg)
      file(READ ${cached} svg)
    endif()

    # the svg alone, without the size iconify gives it in ems: it scales to
    # what it is drawn in.
    string(FIND "${svg}" "<svg" start)
    if(start LESS 0)
      message(FATAL_ERROR "civue: ${name} is no svg")
    endif()
    string(SUBSTRING "${svg}" ${start} -1 svg)
    string(FIND "${svg}" ">" close)
    string(SUBSTRING "${svg}" 0 ${close} root)
    string(SUBSTRING "${svg}" ${close} -1 rest)
    string(REGEX REPLACE "[ \t\r\n](width|height)=\"[^\"]*\"" "" root "${root}")
    set(svg "${root}${rest}")

    # an icon painted in currentColor alone is tinted, any other paint keeps
    # its own colors.
    set(color false)
    string(REGEX MATCHALL
      "(fill|stroke|stop-color)[ \t]*[=:][ \t]*[\"']?[^\"';>]*"
      paints "${svg}")
    foreach(paint ${paints})
      string(REGEX REPLACE "^[a-z-]+[ \t]*[=:][ \t]*[\"']?" "" value
        "${paint}")
      string(STRIP "${value}" value)
      string(TOLOWER "${value}" value)
      if(NOT value MATCHES "^(currentcolor|none|transparent|inherit)?$")
        set(color true)
      endif()
    endforeach()

    civue__write(${out}/svg/${set}/${icon}.svg "${svg}")
    string(REPLACE "-" "_" cset "${set}")
    string(REPLACE "-" "_" cicon "${icon}")
    string(APPEND defines
      "#define CIVUE_ICON_${cset}__${cicon} ((civue_icon)${count})\n")
    string(APPEND arrays "static const char icon_${count}[] = {\n"
      "#embed \"svg/${set}/${icon}.svg\"\n};\n")
    string(APPEND entries "  {icon_${count}, sizeof icon_${count}, ${color}},\n")
    math(EXPR count "${count} + 1")
  endforeach()

  string(CONCAT header "#ifndef CIVUE_ICONS_GENERATED_H\n"
    "#define CIVUE_ICONS_GENERATED_H\n\n${defines}\n#endif\n")
  set(source "#include <civue/icons.h>\n\ntypedef int civue__no_icons;\n")
  if(count)
    string(CONCAT source "#include <civue/icons.h>\n\n${arrays}\n"
      "static const civue_icon_svg icons[] = {\n${entries}};\n\n"
      "[[gnu::constructor]] static void preset_icons(void) {\n"
      "  civue_icons_preset(icons, ${count});\n}\n")
  endif()
  civue__write(${out}/civue_icons.h "${header}")
  civue__write(${out}/civue_icons.c "${source}")
  return()
endif()
# c2y and the defer TS take clang 22, newer than the one Xcode ships.
if(APPLE AND NOT CMAKE_C_COMPILER AND NOT DEFINED ENV{CC})
  find_program(CMAKE_C_COMPILER clang
    PATHS /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin NO_DEFAULT_PATH)
  set(CMAKE_OBJC_COMPILER ${CMAKE_C_COMPILER} CACHE FILEPATH "objc compiler")
endif()

project(civue VERSION 0.0.0 LANGUAGES C)

# cmake knows no standard past C23, so the flags are given by hand.
set(CIVUE_C2Y -std=gnu2y -fdefer-ts)
include(CheckCCompilerFlag)
check_c_compiler_flag(-fdefer-ts CIVUE_HAS_DEFER)
if(NOT CIVUE_HAS_DEFER)
  message(FATAL_ERROR
    "civue is C2y with the defer TS, set CC to clang 22 or later")
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ${PROJECT_IS_TOP_LEVEL})

if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_CONFIGURATION_TYPES
  AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "build type" FORCE)
endif()

option(CIVUE_BUILD_EXAMPLES "build the civue examples"
  ${PROJECT_IS_TOP_LEVEL})

# a parent project may already provide cilo, otherwise it is fetched,
# from a checkout next to this one when there is.
include(FetchContent)
get_filename_component(local ${CMAKE_CURRENT_SOURCE_DIR}/../ciko-cilo ABSOLUTE)
if(NOT FETCHCONTENT_SOURCE_DIR_CILO AND EXISTS ${local}/CMakeLists.txt)
  set(FETCHCONTENT_SOURCE_DIR_CILO ${local})
endif()
if(NOT TARGET cilo::cilo)
  FetchContent_Declare(cilo
    GIT_REPOSITORY https://code.vexcited.com/ciko/cilo.git
    GIT_TAG main)
  FetchContent_MakeAvailable(cilo)
endif()

# civue_embed_shaders(<target> PREFIX <name> [INCLUDE <dir>...]
#   SOURCES <file>...) compiles shaders for the gpu of the platform and
# embeds them in <target>. on macos each .metal file becomes
# <name>_<file>_metallib, on linux each .vert, .frag or .comp file becomes
# <name>_<file>_<ext>, spir-v for vulkan 1.2, with a _len next to it. the
# other platform's files are skipped, and windows, which draws on the cpu,
# compiles none.
function(civue_embed_shaders target)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "PREFIX" "INCLUDE;SOURCES")
  if(NOT arg_PREFIX)
    message(FATAL_ERROR "civue_embed_shaders: PREFIX is required")
  endif()

  set(gen ${CMAKE_CURRENT_BINARY_DIR}/${arg_PREFIX}_shaders)
  file(MAKE_DIRECTORY ${gen})

  set(includes)
  set(depends)
  foreach(dir ${arg_INCLUDE})
    list(APPEND includes -I ${dir})
    file(GLOB headers CONFIGURE_DEPENDS ${dir}/*.h ${dir}/*.glsl)
    list(APPEND depends ${headers})
  endforeach()

  set(outputs)
  set(source "#include <stddef.h>\n")

  if(APPLE)
    set(min ${CMAKE_OSX_DEPLOYMENT_TARGET})
    if(NOT min)
      set(min 14.0)
    endif()

    foreach(shader ${arg_SOURCES})
      if(NOT shader MATCHES "\\.metal$")
        continue()
      endif()

      get_filename_component(name ${shader} NAME_WE)
      set(air ${gen}/${name}.air)
      set(lib ${gen}/${name}.metallib)
      set(var ${arg_PREFIX}_${name}_metallib)

      add_custom_command(OUTPUT ${lib}
        COMMAND xcrun -sdk macosx metal -std=metal3.1
          -mmacosx-version-min=${min} -ffast-math -fpreserve-invariance
          ${includes} -c ${shader} -o ${air}
        COMMAND xcrun -sdk macosx metallib ${air} -o ${lib}
        DEPENDS ${shader} ${depends}
        COMMENT "metal ${name}")

      list(APPEND outputs ${lib})
      string(APPEND source
        "const unsigned char ${var}[] = {\n"
        "#embed \"${name}.metallib\"\n};\n"
        "const size_t ${var}_len = sizeof ${var};\n")
    endforeach()
  elseif(NOT WIN32)
    find_program(CIVUE_GLSLC glslc REQUIRED)

    foreach(shader ${arg_SOURCES})
      if(NOT shader MATCHES "\\.(vert|frag|comp)$")
        continue()
      endif()

      get_filename_component(file ${shader} NAME)
      string(REPLACE "." "_" name ${file})
      set(spv ${gen}/${name}.spv)
      set(var ${arg_PREFIX}_${name})

      add_custom_command(OUTPUT ${spv}
        COMMAND ${CIVUE_GLSLC} --target-env=vulkan1.2 -O ${includes}
          ${shader} -o ${spv}
        DEPENDS ${shader} ${depends}
        COMMENT "glslc ${file}")

      list(APPEND outputs ${spv})
      string(APPEND source
        "alignas(4) const unsigned char ${var}[] = {\n"
        "#embed \"${name}.spv\"\n};\n"
        "const size_t ${var}_len = sizeof ${var};\n")
    endforeach()
  endif()

  set(embedded ${gen}/embedded.c)
  file(GENERATE OUTPUT ${embedded} CONTENT "${source}")
  set_source_files_properties(${embedded} PROPERTIES
    GENERATED TRUE
    OBJECT_DEPENDS "${outputs}"
    COMPILE_OPTIONS "--embed-dir=${gen}")
  target_sources(${target} PRIVATE ${embedded})
endfunction()

# civue_icons(<target> [ICONS <set:name>...] [COLLECTIONS <set>=<dir>...]
#   [CACHE <dir>] [API <url>]) gives <target> the iconify icons its sources
# name with icon(set, name) or CIVUE_ICON(set, name), and the ones in ICONS,
# like unplugin-icons does. each is fetched once from iconify's api into
# CACHE, ~/.cache/civue/icons unless given, or read as <dir>/<name>.svg for
# a set of COLLECTIONS, then embedded in <target> as it builds. call it once
# the target has its sources.
function(civue_icons target)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "CACHE;API" "ICONS;COLLECTIONS")
  set(gen ${CMAKE_CURRENT_BINARY_DIR}/${target}_icons)

  if(NOT arg_CACHE AND DEFINED ENV{XDG_CACHE_HOME})
    set(arg_CACHE $ENV{XDG_CACHE_HOME}/civue/icons)
  elseif(NOT arg_CACHE AND DEFINED ENV{HOME})
    set(arg_CACHE $ENV{HOME}/.cache/civue/icons)
  elseif(NOT arg_CACHE)
    set(arg_CACHE ${CMAKE_BINARY_DIR}/civue-icons)
  endif()
  cmake_path(ABSOLUTE_PATH arg_CACHE)
  if(NOT arg_API)
    set(arg_API https://api.iconify.design)
  endif()

  get_target_property(sources ${target} SOURCES)
  get_target_property(base ${target} SOURCE_DIR)
  set(files)
  foreach(source ${sources})
    if(source MATCHES "\\$<")
      continue()
    endif()
    cmake_path(ABSOLUTE_PATH source BASE_DIRECTORY ${base}
      OUTPUT_VARIABLE path)
    if(EXISTS ${path})
      list(APPEND files ${path})
    endif()
  endforeach()

  set(collections)
  set(svgs)
  foreach(pair ${arg_COLLECTIONS})
    string(REGEX REPLACE "=.*" "" set "${pair}")
    string(REGEX REPLACE "^[^=]*=" "" dir "${pair}")
    cmake_path(ABSOLUTE_PATH dir)
    list(APPEND collections "${set}=${dir}")
    file(GLOB found CONFIGURE_DEPENDS ${dir}/*.svg)
    list(APPEND svgs ${found})
  endforeach()

  file(CONFIGURE OUTPUT ${gen}/config.cmake @ONLY CONTENT
    "set(sources [==[${files}]==])\nset(extra [==[${arg_ICONS}]==])\n\
set(collections [==[${collections}]==])\nset(cache [==[${arg_CACHE}]==])\n\
set(api [==[${arg_API}]==])\nset(out [==[${gen}]==])\n")

  add_custom_command(
    OUTPUT ${gen}/civue_icons.stamp
    BYPRODUCTS ${gen}/civue_icons.h ${gen}/civue_icons.c
    COMMAND ${CMAKE_COMMAND} -DCIVUE_ICONS_CONFIG=${gen}/config.cmake
      -P ${CMAKE_CURRENT_FUNCTION_LIST_FILE}
    COMMAND ${CMAKE_COMMAND} -E touch ${gen}/civue_icons.stamp
    DEPENDS ${files} ${svgs} ${gen}/config.cmake
      ${CMAKE_CURRENT_FUNCTION_LIST_FILE}
    COMMENT "civue: the icons of ${target}"
    VERBATIM)
  target_sources(${target} PRIVATE ${gen}/civue_icons.c
    ${gen}/civue_icons.stamp)
  target_include_directories(${target} PRIVATE ${gen})
endfunction()

set(CIVUE_SOURCES
  src/base.c src/draw.c src/editing.c src/field.c src/icons.c src/images.c
  src/layout.c src/numfield.c src/png.c src/raster.c
  src/richedit.c src/richtext.c src/ui.c src/widgets.c src/words.c)

set(CIVUE_DARWIN_SOURCES
  src/darwin/clipboard.m src/darwin/cursors.m src/darwin/filepanel.m
  src/darwin/gfx.m src/darwin/gpu.m src/darwin/image.m
  src/darwin/pasteboard.m
  src/darwin/spell.m src/darwin/svg.m src/darwin/text.c
  src/darwin/video.m src/darwin/webview.m src/darwin/window.m)

set(CIVUE_LINUX_SOURCES
  src/linux/clipboard.c src/linux/cursors.c src/linux/filepanel.c
  src/linux/gfx.c src/linux/image.c src/linux/pasteboard.c src/linux/spell.c
  src/linux/svg.c src/linux/text.c src/linux/vk.c src/linux/window.c)

set(CIVUE_WINDOWS_SOURCES
  src/windows/clipboard.c src/windows/cursors.c src/windows/drop.c
  src/windows/filepanel.c src/windows/gfx.c src/windows/image.c
  src/windows/pasteboard.c src/windows/posix.c src/windows/spell.c
  src/windows/svg.c src/windows/text.c src/windows/video.c
  src/windows/webview.c src/windows/window.c)

if(APPLE)
  enable_language(OBJC)

  add_library(civue STATIC ${CIVUE_SOURCES} ${CIVUE_DARWIN_SOURCES})
  target_compile_options(civue PRIVATE
    $<$<COMPILE_LANGUAGE:OBJC>:-fobjc-arc>)
  target_link_libraries(civue PUBLIC
    "-framework Foundation" "-framework AppKit" "-framework Metal"
    "-framework QuartzCore" "-framework CoreText" "-framework IOSurface"
    "-framework CoreGraphics" "-framework ImageIO"
    "-framework CoreFoundation" "-framework UniformTypeIdentifiers"
    "-framework WebKit" "-framework Carbon" "-framework AVFoundation"
    "-framework CoreMedia" "-framework CoreVideo" objc)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_library(civue STATIC ${CIVUE_SOURCES} ${CIVUE_LINUX_SOURCES})
  target_compile_definitions(civue PRIVATE _GNU_SOURCE)

  find_package(Threads REQUIRED)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(CIVUE_DEPS REQUIRED IMPORTED_TARGET
    vulkan freetype2 harfbuzz fontconfig fribidi librsvg-2.0 gdk-pixbuf-2.0 cairo
    gio-2.0 wayland-client wayland-cursor xkbcommon enchant-2)
  target_link_libraries(civue PUBLIC
    PkgConfig::CIVUE_DEPS Threads::Threads m)

  # png, jpeg and webp are decoded by their own libraries where they are
  # installed, in this process. gdk-pixbuf reads the rest, and those too
  # without them, each image in a process of its own.
  pkg_check_modules(CIVUE_PNG IMPORTED_TARGET libpng)
  pkg_check_modules(CIVUE_JPEG IMPORTED_TARGET libturbojpeg>=3)
  pkg_check_modules(CIVUE_WEBP IMPORTED_TARGET libwebp libwebpdemux)
  # an image in a color profile of its own is moved to srgb by little cms,
  # and left to gdk-pixbuf without it.
  pkg_check_modules(CIVUE_LCMS IMPORTED_TARGET lcms2)

  foreach(format PNG JPEG WEBP LCMS)
    if(CIVUE_${format}_FOUND)
      target_link_libraries(civue PUBLIC PkgConfig::CIVUE_${format})
      target_compile_definitions(civue PRIVATE CIVUE_${format})
    else()
      message(STATUS "civue: no library for ${format}, gdk-pixbuf reads it")
    endif()
  endforeach()

  # the words of chinese, japanese and thai are cut by icu's dictionaries
  # where it is installed.
  pkg_check_modules(CIVUE_ICU IMPORTED_TARGET icu-uc)

  if(CIVUE_ICU_FOUND)
    target_link_libraries(civue PUBLIC PkgConfig::CIVUE_ICU)
    target_compile_definitions(civue PRIVATE CIVUE_ICU)
  else()
    message(STATUS "civue: no icu, a double click takes one ideograph")
  endif()

  # civue_lazy_library(<target> <prefix> <pattern>) has <target> compile
  # against the pkg-config modules found as <prefix> without linking them:
  # the libraries whose names match <pattern> are opened by src/linux/lazy.c
  # when they are first used, by the sonames written here as
  # <prefix>_LIBRARIES in civue_lazy_libraries.h.
  set(CIVUE_LAZY_HEADER ${CMAKE_CURRENT_BINARY_DIR}/lazy/civue_lazy_libraries.h)
  file(WRITE ${CIVUE_LAZY_HEADER}.new "")
  function(civue_lazy_library target prefix pattern)
    set(names)
    foreach(lib ${${prefix}_LINK_LIBRARIES})
      get_filename_component(real ${lib} REALPATH)
      get_filename_component(file ${real} NAME)
      if(file MATCHES "^(lib(${pattern})[^/]*\\.so\\.[0-9]+)")
        list(APPEND names "\"${CMAKE_MATCH_1}\"")
      endif()
    endforeach()
    if(NOT names)
      message(FATAL_ERROR "civue: no library of ${prefix} to open")
    endif()
    list(JOIN names ", " joined)
    file(APPEND ${CIVUE_LAZY_HEADER}.new
      "#define ${prefix}_LIBRARIES ${joined}\n")
    target_include_directories(${target} SYSTEM PRIVATE
      ${${prefix}_INCLUDE_DIRS})
    target_compile_options(${target} PRIVATE ${${prefix}_CFLAGS_OTHER})
  endfunction()
  target_sources(civue PRIVATE src/linux/lazy.c)
  target_include_directories(civue PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/lazy)
  target_link_libraries(civue PUBLIC ${CMAKE_DL_LIBS})

  # videos play through gstreamer where it is installed.
  pkg_check_modules(CIVUE_GSTREAMER IMPORTED_TARGET
    gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0)

  if(CIVUE_GSTREAMER_FOUND)
    target_sources(civue PRIVATE src/linux/video.c)
    civue_lazy_library(civue CIVUE_GSTREAMER "gst(reamer|app|video)-")
  else()
    message(STATUS "civue: no gstreamer, videos are left out")
    target_sources(civue PRIVATE src/linux/novideo.c)
  endif()

  # web views are wpe webkit's where it is installed.
  pkg_check_modules(CIVUE_WPE IMPORTED_TARGET wpe-webkit-2.0 wpe-platform-2.0)

  if(CIVUE_WPE_FOUND)
    target_sources(civue PRIVATE src/linux/webview.c)
    civue_lazy_library(civue CIVUE_WPE "WPE(WebKit|Platform)-")
  else()
    message(STATUS "civue: no wpe webkit, web views are left out")
    target_sources(civue PRIVATE src/linux/nowebview.c)
  endif()

  # written once every library is known, and only when it changed.
  execute_process(COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${CIVUE_LAZY_HEADER}.new ${CIVUE_LAZY_HEADER})

  # the wayland protocols past the core one, their client code generated.
  pkg_get_variable(CIVUE_SCANNER_PATH wayland-scanner wayland_scanner)
  find_program(CIVUE_WAYLAND_SCANNER NAMES wayland-scanner
    HINTS ${CIVUE_SCANNER_PATH} REQUIRED)
  file(GLOB protocols CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/protocols/*.xml)

  set(gen ${CMAKE_CURRENT_BINARY_DIR}/wayland)
  file(MAKE_DIRECTORY ${gen})

  foreach(xml ${protocols})
    get_filename_component(name ${xml} NAME_WE)
    set(header ${gen}/${name}-client-protocol.h)
    set(code ${gen}/${name}-protocol.c)

    add_custom_command(OUTPUT ${header} ${code}
      COMMAND ${CIVUE_WAYLAND_SCANNER} client-header ${xml} ${header}
      COMMAND ${CIVUE_WAYLAND_SCANNER} private-code ${xml} ${code}
      DEPENDS ${xml}
      COMMENT "wayland-scanner ${name}")

    target_sources(civue PRIVATE ${header} ${code})
  endforeach()

  target_include_directories(civue SYSTEM PRIVATE ${gen})
elseif(WIN32)
  # windows draws on the cpu, as linux does without a gpu, and presents
  # through gdi.
  add_library(civue STATIC ${CIVUE_SOURCES} ${CIVUE_WINDOWS_SOURCES})
  target_compile_definitions(civue PRIVATE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX COBJMACROS
    _WIN32_WINNT=0x0A00 WINVER=0x0A00)

  find_package(Threads REQUIRED)
  target_link_libraries(civue PUBLIC
    Threads::Threads user32 gdi32 shell32 ole32 oleaut32 uuid dwmapi imm32
    uxtheme shlwapi comdlg32 dwrite d2d1 windowscodecs mfplat mf mfuuid
    mfreadwrite propsys)

  # web views are webview2's, its runtime found as the app runs: only its
  # header is needed here, from msys2's webview2-loader or microsoft's sdk.
  find_path(CIVUE_WEBVIEW2_INCLUDE WebView2.h)

  if(NOT CIVUE_WEBVIEW2_INCLUDE)
    message(FATAL_ERROR "civue: no WebView2.h, install the webview2-loader "
      "package of msys2 or the WebView2 sdk")
  endif()

  target_include_directories(civue SYSTEM PRIVATE ${CIVUE_WEBVIEW2_INCLUDE})

  # wic reads webp only with a codec the store installs, and never its
  # frames: libwebp does, linked in so that the app ships no dll of it.
  find_library(CIVUE_WEBPDEMUX_A libwebpdemux.a)
  find_library(CIVUE_WEBP_A libwebp.a)
  find_library(CIVUE_SHARPYUV_A libsharpyuv.a)

  if(CIVUE_WEBPDEMUX_A AND CIVUE_WEBP_A AND CIVUE_SHARPYUV_A)
    target_link_libraries(civue PUBLIC
      ${CIVUE_WEBPDEMUX_A} ${CIVUE_WEBP_A} ${CIVUE_SHARPYUV_A})
    target_compile_definitions(civue PRIVATE CIVUE_WEBP)
  else()
    message(STATUS "civue: no static libwebp, wic reads webp where it can")
  endif()
else()
  message(FATAL_ERROR "civue runs on macOS, Linux and Windows")
endif()

add_library(civue::civue ALIAS civue)

civue_embed_shaders(civue PREFIX civue SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/shaders/ui.metal
  ${CMAKE_CURRENT_SOURCE_DIR}/shaders/ui.vert
  ${CMAKE_CURRENT_SOURCE_DIR}/shaders/ui.frag)

target_include_directories(civue PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
# an app of civue is C2y like it, cmake having no c_std_2y to ask for.
target_compile_options(civue PUBLIC
  "$<$<COMPILE_LANGUAGE:C,OBJC>:${CIVUE_C2Y}>")
target_link_libraries(civue PUBLIC cilo::cilo)
# nothing here reads errno after a square root or traps on a float, and
# without the promise of either a sqrtf is a call into libm on linux.
target_compile_options(civue PRIVATE
  -fno-strict-aliasing -fno-math-errno -fno-trapping-math -Wall -Wextra
  -Wno-unused-parameter -Wno-missing-field-initializers -Wno-sign-compare)
set_target_properties(civue PROPERTIES POSITION_INDEPENDENT_CODE ON)

# each example is a project of its own, built here against this civue.
if(CIVUE_BUILD_EXAMPLES)
  file(GLOB examples LIST_DIRECTORIES true CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/examples/*)
  foreach(example ${examples})
    if(EXISTS ${example}/CMakeLists.txt)
      add_subdirectory(${example})
    endif()
  endforeach()
endif()
