cmake_minimum_required(VERSION 3.16)
project(toyc_optimizer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(compiler
    src/ParserDescent.cpp
    src/Lexer.cpp
    src/tree.cpp
    src/ir.cpp
    src/codegen.cpp
    src/optimizer.cpp
    src/mem2reg.cpp
    src/advanced.cpp
)

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_executable(phi_fixture tests/test_phi_codegen.cpp src/ir.cpp src/codegen.cpp)
        add_executable(optimizer_fixture
            tests/test_optimizer_fixture.cpp
            src/ir.cpp src/optimizer.cpp src/mem2reg.cpp src/advanced.cpp
        )
        add_test(NAME optimizer_tests
            COMMAND ${CMAKE_COMMAND} -E env
                TOYC_COMPILER=$<TARGET_FILE:compiler>
                TOYC_PHI_FIXTURE=$<TARGET_FILE:phi_fixture>
                TOYC_OPTIMIZER_FIXTURE=$<TARGET_FILE:optimizer_fixture>
                ${Python3_EXECUTABLE} -m unittest discover
                    -s ${CMAKE_CURRENT_SOURCE_DIR}/tests -p test_*.py
        )
    endif()
endif()
