# A fresh checkout must select the manifest's commit even when upstream has moved.
find_program(GIT_EXECUTABLE git REQUIRED)
file(REMOVE_RECURSE "${WORK_DIR}")
set(upstream "${WORK_DIR}/upstream")
set(repo "${WORK_DIR}/repo")
file(MAKE_DIRECTORY "${upstream}/scripts/buildsystems" "${repo}/cmake")
file(COPY "${SHIM}" DESTINATION "${repo}/cmake")
file(WRITE "${repo}/CMakeLists.txt" "cmake_minimum_required(VERSION 3.29)\nproject(probe LANGUAGES NONE)\n")
file(WRITE "${upstream}/vcpkg" "")
file(WRITE "${upstream}/scripts/buildsystems/vcpkg.cmake" "# compatible snapshot\n")

function(upstream_git)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -c user.name=Aloe -c user.email=test@example.invalid
            -c commit.gpgsign=false ${ARGV} WORKING_DIRECTORY "${upstream}"
            COMMAND_ERROR_IS_FATAL ANY OUTPUT_VARIABLE output OUTPUT_STRIP_TRAILING_WHITESPACE)
    set(git_output "${output}" PARENT_SCOPE)
endfunction()

upstream_git(init --quiet)
upstream_git(add .)
upstream_git(commit --quiet -m baseline)
upstream_git(rev-parse HEAD)
file(WRITE "${repo}/vcpkg.json" "{\"builtin-baseline\":\"${git_output}\"}\n")
file(WRITE "${upstream}/scripts/buildsystems/vcpkg.cmake" "message(FATAL_ERROR \"unexpected upstream HEAD\")\n")
upstream_git(commit -am newer --quiet)

execute_process(COMMAND "${CMAKE_COMMAND}" -E env --unset=VCPKG_ROOT
        "${CMAKE_COMMAND}" -G Ninja -S "${repo}" -B "${WORK_DIR}/build"
        "-DCMAKE_TOOLCHAIN_FILE=${repo}/cmake/vcpkg-bootstrap.cmake"
        "-DVCPKG_BOOTSTRAP_URL=${upstream}" COMMAND_ERROR_IS_FATAL ANY)
