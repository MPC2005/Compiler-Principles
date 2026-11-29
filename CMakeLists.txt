cmake_minimum_required(VERSION 3.16)
project(toyc_compiler LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(compiler
    src/ParserDescent.cpp
    src/Lexer.cpp
    src/tree.cpp
    src/ir.cpp
    src/codegen.cpp
)
