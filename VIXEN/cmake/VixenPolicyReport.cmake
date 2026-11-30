# VixenPolicyReport.cmake
#
# Writes the value of every CMake policy as the including scope sees it to
# <build>/cmake-policies.txt, one "CMPnnnn NEW|OLD|unset" line each. Include it with NO_POLICY_SCOPE
# right after cmake_minimum_required.
#
# Why it exists: the root cmake_minimum_required was written `3.15..4.2` (two dots) for months. That
# is not a version range, so every policy newer than 3.15 stayed unset and nothing said so; the
# first visible effect was FetchContent running a sub-build per dependency on every configure
# (CMP0168). The report makes the policy state of a build tree a file that can be read and diffed.
set(_vixen_policy_report "")
foreach(_vixen_policy_number RANGE 0 400)
    if(_vixen_policy_number LESS 10)
        set(_vixen_policy "CMP000${_vixen_policy_number}")
    elseif(_vixen_policy_number LESS 100)
        set(_vixen_policy "CMP00${_vixen_policy_number}")
    else()
        set(_vixen_policy "CMP0${_vixen_policy_number}")
    endif()
    if(POLICY ${_vixen_policy})
        cmake_policy(GET ${_vixen_policy} _vixen_policy_value)
        if(_vixen_policy_value STREQUAL "")
            set(_vixen_policy_value "unset")
        endif()
        string(APPEND _vixen_policy_report "${_vixen_policy} ${_vixen_policy_value}\n")
    endif()
endforeach()
file(WRITE "${CMAKE_BINARY_DIR}/cmake-policies.txt" "${_vixen_policy_report}")
unset(_vixen_policy_report)
unset(_vixen_policy_number)
unset(_vixen_policy)
unset(_vixen_policy_value)
