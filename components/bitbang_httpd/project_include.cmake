# bitbang_embed_web(<prefix>)
#
# Call after idf_component_register. Compiles every file in this component's
# web/ into the component, gzipped, through web_embed.py, as
# <prefix>_web_find() and <prefix>_web_build[]. bitbang.c registers each
# component's table with bitbang_httpd, which serves the files at
# /__bitbang__/<name> -- the device's own copy of the browser code that speaks
# its API (local_access.md, "Where the device's UI comes from").
#
# The list is read when CMake configures, and again whenever web/ changes
# (CONFIGURE_DEPENDS), so adding a file needs nothing more than adding it.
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
    file(GLOB web_files CONFIGURE_DEPENDS "${COMPONENT_DIR}/web/*")
    if(NOT web_files)
        message(FATAL_ERROR "bitbang_embed_web: nothing in ${COMPONENT_DIR}/web")
    endif()
    idf_build_get_property(python PYTHON)
    set(out "${CMAKE_CURRENT_BINARY_DIR}/${prefix}_web.c")
    add_custom_command(
        OUTPUT "${out}"
        COMMAND "${python}" "${BITBANG_WEB_EMBED_PY}" "${prefix}" "${out}" ${web_files}
        DEPENDS ${web_files} "${BITBANG_WEB_EMBED_PY}"
        COMMENT "Embedding ${prefix} web files"
        VERBATIM)
    target_sources(${COMPONENT_LIB} PRIVATE "${out}")
endfunction()
