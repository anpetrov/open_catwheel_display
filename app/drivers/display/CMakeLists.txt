# Copyright (c) 2026 Open Catwheel Display
# SPDX-License-Identifier: Apache-2.0

# Compiled into the app target rather than a zephyr_library() so that the
# application's include path (app/include, where panel_il3895.h lives)
# applies without repeating it here. The header is shared code, not driver
# internals: src/display.c includes it, and the two must agree.
target_sources(app PRIVATE panel_il3895.c)
