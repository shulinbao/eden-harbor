# OpenPak host layer (openpak-client, core protocol subset), part of core.
# Included from src/core/CMakeLists.txt. The LLE guest-process files
# (guest_client, guest_ipc_trace, real_firmware, bcat_key_patch) are not used.

set(OPENPAK_SOURCES
    openpak/account.cpp
    openpak/account.h
    openpak/baas.cpp
    openpak/baas.h
    openpak/baas_blocks.cpp
    openpak/baas_detail.h
    openpak/baas_models.h
    openpak/baas_parsing.cpp
    openpak/baas_requests.cpp
    openpak/bcat.cpp
    openpak/bcat.h
    openpak/boot_connection.cpp
    openpak/boot_connection.h
    openpak/friend_structs.cpp
    openpak/friend_structs.h
    openpak/friends_cache.cpp
    openpak/friends_cache.h
    openpak/network_ceiling.cpp
    openpak/network_profile.cpp
    openpak/network_profile.h
    openpak/olsc.cpp
    openpak/olsc.h
    openpak/olsc_transfer.cpp
    openpak/olsc_transfer.h
    openpak/platform.cpp
    openpak/platform.h
    openpak/platform_titles.cpp
    openpak/platform_titles.h
    openpak/presence_state.cpp
    openpak/presence_state.h
    openpak/push.cpp
    openpak/push.h
    openpak/secret_store.cpp
    openpak/secret_store.h
    openpak/service_hooks.cpp
    openpak/service_hooks.h
    openpak/session.cpp
    openpak/session.h
    openpak/session_detail.h
)

target_sources(core PRIVATE
    ${OPENPAK_SOURCES}
    openpak/async_worker.cpp
    openpak/async_worker.h
)

# OpenPak talks HTTP to its BaaS (httplib) and formats with fmt/nlohmann_json. Upstream removed
# these from core's link libraries, so declare them here where the port needs them.
target_link_libraries(core PRIVATE fmt::fmt nlohmann_json::nlohmann_json httplib::httplib)
