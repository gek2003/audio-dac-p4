# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.5)

# PROJECT_VER задаётся ДО project.cmake: иначе IDF берёт версию из git describe
# (получалось "c661544-dirty", и skip по версии не мог сработать).
# Схема:
#   3.1.0-bt1  - накат BT-сборки (сейчас)
#   3.1.0      - рабочая версия, skip сверяется с ней
#   3.1.0-btN  - будущий принудительный апдейт: поставить, прошить, вернуть 3.1.0
set(PROJECT_VER "3.1.0")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(eh_cp_wifi_sta)
