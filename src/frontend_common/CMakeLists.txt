# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# SPDX-FileCopyrightText: 2023 yuzu Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

add_library(frontend_common STATIC
    config.cpp
    config.h
    content_manager.h
    firmware_manager.h
    firmware_manager.cpp
    data_manager.h data_manager.cpp
    settings_generator.h settings_generator.cpp
    mod_manager.h mod_manager.cpp)

if (ENABLE_UPDATE_CHECKER)
    target_sources(frontend_common PRIVATE
        update_checker.cpp
        update_checker.h)
endif()

# OpenPak's credentials in the OS password store: one backend per platform (secret_store.h).
target_sources(frontend_common PRIVATE secret_store.cpp secret_store.h)
if (ANDROID)
    target_sources(frontend_common PRIVATE secret_store_android.cpp)
endif()
# secret_store.cpp namespaces credentials with SHA-256 of the NAND path.
target_link_libraries(frontend_common PRIVATE OpenSSL::Crypto)

create_target_directory_groups(frontend_common)
target_link_libraries(frontend_common
    PUBLIC core SimpleIni::SimpleIni
    PRIVATE common Boost::headers)
