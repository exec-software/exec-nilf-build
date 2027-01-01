cmake_minimum_required(VERSION 3.20)

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/NilVersion.cmake")
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(nilbuild VERSION "${NIL_VERSION_NUMERIC}" LANGUAGES CXX)
endif()

include(GNUInstallDirs)
add_executable(nilbuild main.cpp ../nilcompiler/src/nildata.cpp)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(nilbuild PRIVATE
        ../nilcompiler/src/secure_file_io.cpp
        ../nilcompiler/src/secure_workspace_mutation.cpp
        ../nilcompiler/src/secure_workspace_remove.cpp)
endif()
nil_apply_version(nilbuild)
target_compile_features(nilbuild PRIVATE cxx_std_17)
if(WIN32)
    target_link_libraries(nilbuild PRIVATE advapi32)
endif()
install(TARGETS nilbuild RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

# The framework registers niltest after nilbuild. Its target is available
# when CMake evaluates the test command's generator expressions.
if(BUILD_TESTING AND CMAKE_PROJECT_NAME STREQUAL "NILFramework")
    find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
    add_test(NAME nilbuild.project-replay
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/project_replay.py"
            --builder $<TARGET_FILE:nilbuild>
            --tester $<TARGET_FILE:niltest>
            --compiler $<TARGET_FILE:nilcompiler>
            --interpreter $<TARGET_FILE:nilinterpreter>
            --llvm "$<IF:$<BOOL:${NIL_ENABLE_LLVM}>,ON,OFF>")
    set_tests_properties(nilbuild.project-replay PROPERTIES LABELS "tools;project;testing;routes" TIMEOUT 300)
endif()

if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET nilcompiler AND TARGET nilinterpreter)
    find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
    add_test(NAME nilbuild.workspace-layout
        COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/guarded_layout.py" $<TARGET_FILE:nilbuild>)
    set_tests_properties(nilbuild.workspace-layout PROPERTIES LABELS "tools;project;linux;rc" TIMEOUT 30)
    add_test(NAME nilbuild.workspace-project-contract
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../tests/tools/workspace_project_contract.py"
            --builder $<TARGET_FILE:nilbuild>
            --compiler $<TARGET_FILE:nilcompiler>
            --interpreter $<TARGET_FILE:nilinterpreter>
            --native "${NIL_ENABLE_LLVM}"
            --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/../nilstd/src")
    set_tests_properties(nilbuild.workspace-project-contract PROPERTIES LABELS "tools;project;linux;rc" TIMEOUT 60)
    add_test(NAME nilbuild.workspace-standalone-file-contract
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../tests/tools/workspace_standalone_file_contract.py"
            --builder $<TARGET_FILE:nilbuild>
            --compiler $<TARGET_FILE:nilcompiler>
            --interpreter $<TARGET_FILE:nilinterpreter>
            --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/../nilstd/src")
    set_tests_properties(nilbuild.workspace-standalone-file-contract PROPERTIES LABELS "tools;project;linux;rc" TIMEOUT 60)
    if(TARGET nildebugger)
        add_test(NAME nilbuild.workspace-debug-project-contract
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/../tests/tools/workspace_debug_project_contract.py"
                --builder $<TARGET_FILE:nilbuild>
                --compiler $<TARGET_FILE:nilcompiler>
                --interpreter $<TARGET_FILE:nilinterpreter>
                --debugger $<TARGET_FILE:nildebugger>
                --stdlib "${CMAKE_CURRENT_SOURCE_DIR}/../nilstd/src")
        set_tests_properties(nilbuild.workspace-debug-project-contract
            PROPERTIES LABELS "tools;project;debugger;linux;rc" TIMEOUT 60)
    endif()
endif()
