# Host tests for the settings protocol.
#
#   idf.py --preview set-target linux
#   idf.py build && ./build/bitbang_settings_host_test.elf
#
# Runs the real bitbang_settings.c against the real cJSON and the real FreeRTOS
# POSIX port -- so the mutex is a mutex rather than a stub -- with no device and
# no browser.
#
# components/ holds one symlink, to bitbang_settings and nothing else. Pointing
# at the whole components tree does not work: the component manager resolves
# every idf_component.yml it can see whatever COMPONENTS says, and
# bitbang_signaling asks for a websocket client that has no linux build.
cmake_minimum_required(VERSION 3.16)
list(APPEND EXTRA_COMPONENT_DIRS "components")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(bitbang_settings_host_test)
