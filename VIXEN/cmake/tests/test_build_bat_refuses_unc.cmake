# build.bat must not configure or build a tree it reaches over a UNC path: a WSL worktree is read over
# 9P there, which made the same units 88 times slower than on C: (median, 264 units) and ran six
# framegate0b-w3 builds into the queue's 3 h limit. A \\.\ path is a UNC-shaped name of this very
# checkout, so the check needs no share. Windows only.
get_filename_component(repo "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
file(TO_NATIVE_PATH "${repo}" repo)

foreach(action configure build all)
    execute_process(COMMAND cmd.exe /d /c "\\\\.\\${repo}\\build.bat" ${action} vixen-ninja-release no-such-target
        WORKING_DIRECTORY "$ENV{SystemRoot}" RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
    if(rc EQUAL 0 OR NOT out MATCHES "refusing to ${action} from a WSL or network path")
        message(FATAL_ERROR "build.bat ${action} from a UNC path must be refused: rc=${rc}\n${out}")
    endif()
    if(NOT out MATCHES "tools/vixen-native\\.sh --lane")
        message(FATAL_ERROR "the refusal must name the native checkout route:\n${out}")
    endif()
endforeach()
message(STATUS "build.bat refuses to configure or build over a UNC path and names the native route")
