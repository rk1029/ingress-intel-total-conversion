cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# 韌體版號：開機 log 的 App version（esp_app_get_description()->version）
set(PROJECT_VER "0.1.0")

project(iitc_display)
