cmake_minimum_required(VERSION 3.16)
project(problem_029 C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_executable(code main.c)
target_compile_options(code PRIVATE -O2 -Wall -Wextra -Wpedantic)

