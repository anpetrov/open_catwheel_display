#-------------------------------------------------------------------------------
# Zephyr Example Application
#
# Copyright (c) 2021 Nordic Semiconductor ASA
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.13.1)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(app LANGUAGES C)

# app/include: headers shared between the application and the out-of-tree
# drivers under app/drivers, e.g. panel_il3895.h. PRIVATE is enough -- this
# is one executable -- but the directory has to be on the app target itself,
# because the driver sources below are compiled as part of that target.
target_include_directories(app PRIVATE include)

target_sources(app PRIVATE src/main.c)
target_sources(app PRIVATE src/low_power.c)
target_sources(app PRIVATE src/display.c)
target_sources(app PRIVATE src/dashboard.c)
target_sources(app PRIVATE src/mqtt_client.c)
target_sources_ifdef(CONFIG_PANEL_IL3895_SHELL app PRIVATE src/panel_shell.c)

# Out-of-tree drivers: the forked panel driver (app/drivers/display).
add_subdirectory(drivers)
