cmake_minimum_required(VERSION 3.20)

project(qt_workbench LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 REQUIRED COMPONENTS Widgets)

add_executable(qt_workbench
    main.cpp
    MainWindow.h
    MainWindow.cpp
)

target_link_libraries(qt_workbench PRIVATE Qt6::Widgets)
