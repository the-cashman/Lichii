# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

# Runs the Qt frontend with -h/--help and -v/--version: each prints to stdout and exits 0
# without starting the GUI. Usage: cmake -DLICHII=<path to lichii> -P check.cmake

if(NOT LICHII)
    message(FATAL_ERROR "Pass -DLICHII=<path to lichii>")
endif()

# expect_output(<text> [NOT <text>] ARGS <arguments>...)
function(expect_output expected)
    cmake_parse_arguments(PARSE_ARGV 1 check "" "NOT" "ARGS")
    execute_process(COMMAND "${LICHII}" ${check_ARGS}
                    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error
                    TIMEOUT 60)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "lichii ${check_ARGS} exited with ${result}\nstdout:\n${output}\nstderr:\n${error}")
    endif()
    string(FIND "${output}" "${expected}" position)
    if(position EQUAL -1)
        message(FATAL_ERROR "lichii ${check_ARGS} printed no '${expected}'\nstdout:\n${output}\nstderr:\n${error}")
    endif()
    if(check_NOT)
        string(FIND "${output}" "${check_NOT}" position)
        if(NOT position EQUAL -1)
            message(FATAL_ERROR "lichii ${check_ARGS} printed '${check_NOT}'\nstdout:\n${output}")
        endif()
    endif()
    message(STATUS "lichii ${check_ARGS}: ok")
endfunction()

set(help "Display this help and exit")
set(ENV{QT_QPA_PLATFORM} offscreen)
expect_output("${help}" ARGS --help)
expect_output("${help}" ARGS -h)
expect_output("Lichii " NOT "${help}" ARGS --version)
expect_output("Lichii " NOT "${help}" ARGS -v)
# Arguments QApplication takes for itself are not read as Lichii's options: -stylesheet as -h.
expect_output("Lichii " NOT "${help}" ARGS -platform offscreen -stylesheet none.qss --version)

if(CMAKE_HOST_UNIX AND NOT CMAKE_HOST_APPLE)
    # With no display to connect to, creating the QApplication would abort: --help must answer
    # before it.
    set(ENV{QT_QPA_PLATFORM} xcb)
    set(ENV{DISPLAY} :255)
    unset(ENV{WAYLAND_DISPLAY})
    expect_output("${help}" ARGS --help)
endif()
