# Host tests for the device challenge and the fingerprint check.
#
#   idf.py --preview set-target linux
#   idf.py build && ./build/bitbang_verify_host_test.elf
#
# Runs the real verify_binding.c against the real cJSON and mbedtls, with no
# device and no browser. main/ compiles that one file directly: the rest of
# bitbang_signaling needs a websocket client that has no linux build, so the
# component itself is not pulled in.
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(bitbang_verify_host_test)
