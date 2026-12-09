# bitbang_embed_web(<prefix> [DIR <dir>])
#
# Call after idf_component_register. Compiles every file under <dir> (default
# web), subfolders included, into the component through web_embed.py, as
# <prefix>_web_find() and <prefix>_web_build[]. Text is stored gzipped, and
# formats that are compressed already (JPEG, PNG, fonts, ...) as they are:
# a file is gzipped only if that makes it smaller. Files are named by their
# path under <dir>: index.html, images/photo.jpg.
#
# bitBang's own components use it for the browser code that speaks the
# device's API, which bitbang_httpd serves at /__bitbang__/<name>
# (local_access.md, "Where the device's UI comes from"); those names are
# flat. An app uses it for its own pages, sent from its handlers with
# bitbang_send_web (bitbang.h).
#
# The list is read when CMake configures, and again whenever the folder
# changes (CONFIGURE_DEPENDS), so adding a file needs nothing more than adding
# it.
#
# ESP-IDF includes a component's project_include.cmake into the project
# before any component's CMakeLists, so every component in a build that has
# bitbang_httpd can call this without knowing where bitbang_httpd is -- in
# this repo's components/, or in managed_components/ from the registry.
set(BITBANG_WEB_EMBED_PY "${CMAKE_CURRENT_LIST_DIR}/web_embed.py")

function(bitbang_embed_web prefix)
    # The requirements pass runs this file as a script, where there is no
    # target to add to and no custom commands.
    if(CMAKE_BUILD_EARLY_EXPANSION)
        return()
    endif()
    cmake_parse_arguments(arg "" "DIR" "" ${ARGN})
    if(NOT arg_DIR)
        set(arg_DIR "web")
    endif()
    set(root "${COMPONENT_DIR}/${arg_DIR}")
    file(GLOB_RECURSE web_files CONFIGURE_DEPENDS "${root}/*")
    if(NOT web_files)
        message(FATAL_ERROR "bitbang_embed_web: nothing in ${root}")
    endif()
    idf_build_get_property(python PYTHON)
    set(out "${CMAKE_CURRENT_BINARY_DIR}/${prefix}_web.c")
    add_custom_command(
        OUTPUT "${out}"
        COMMAND "${python}" "${BITBANG_WEB_EMBED_PY}" "${prefix}" "${out}" "${root}" ${web_files}
        DEPENDS ${web_files} "${BITBANG_WEB_EMBED_PY}"
        COMMENT "Embedding ${prefix} web files"
        VERBATIM)
    target_sources(${COMPONENT_LIB} PRIVATE "${out}")
endfunction()
