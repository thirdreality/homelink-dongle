cmake_minimum_required(VERSION 3.15)

find_package(bouffalo_sdk REQUIRED HINTS $ENV{BL_SDK_BASE})

sdk_add_include_directories(.)
target_sources(app PRIVATE hl_io.c)

# --- P1: Muse noise_core (vendored, see third_party/noise_core/UPSTREAM_COMMIT) + on-target self test ---
set(NOISE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/noise_core)
set(HL_CXX_SRCS
    ${NOISE_DIR}/src/ClientSession.cpp
    ${NOISE_DIR}/src/InitiatorHandshake.cpp
    ${NOISE_DIR}/src/MbedtlsCryptoBackend.cpp
    ${NOISE_DIR}/src/ServiceCodec.cpp
    ${NOISE_DIR}/src/Status.cpp
    ${NOISE_DIR}/src/Transport.cpp
    ${NOISE_DIR}/src/TransportFrameCodec.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/noise_selftest/noise_selftest.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/port/cxx_runtime.cpp
)
target_sources(app PRIVATE ${HL_CXX_SRCS})
target_include_directories(app PRIVATE ${NOISE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/noise_selftest)
# SDK default for C++ is -std=c++11; noise_core needs C++17. Per-source options come after the SDK's.
set_source_files_properties(${HL_CXX_SRCS} PROPERTIES COMPILE_OPTIONS
    "-std=gnu++17;-fno-threadsafe-statics;-fno-exceptions;-fno-rtti;-DNOISE_CORE_FREERTOS_MUTEX;-DNOISE_BUILDING_TESTS")

# --- P2: ESP-IDF shim layer (port/) + upstream Muse logic files (muse/, byte-identical except diagnostic_log.h guard) ---
set(HL_MUSE_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/muse/config_store.c
    ${CMAKE_CURRENT_SOURCE_DIR}/muse/wifi_known.c
    ${CMAKE_CURRENT_SOURCE_DIR}/muse/diagnostic_log.c
    ${CMAKE_CURRENT_SOURCE_DIR}/muse/identity.c
    ${CMAKE_CURRENT_SOURCE_DIR}/muse/stack_monitor.c
    ${CMAKE_CURRENT_SOURCE_DIR}/muse/pairing_transcript.c
    ${CMAKE_CURRENT_SOURCE_DIR}/muse/pairing_signer_policy.c
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_nvs_lfs.c
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_esp_port.c
    ${CMAKE_CURRENT_SOURCE_DIR}/p2_selftest/p2_selftest.c
)
target_sources(app PRIVATE ${HL_MUSE_SRCS})
# port/include only for these files, so the SDK never sees our esp_*.h / freertos/*.h shims.
# -std=gnu11: SDK default is gnu99, where newlib sys/cdefs.h turns _Atomic(T) into a plain struct and breaks
# upstream diagnostic_log.c's <stdatomic.h> use. ESP-IDF and upstream host tests build these files as C11+.
set_source_files_properties(${HL_MUSE_SRCS} PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include;${CMAKE_CURRENT_SOURCE_DIR}/muse"
    COMPILE_OPTIONS "-std=gnu11;-include;sdkconfig.h;-DDIAGNOSTIC_LOG_CAPACITY_BYTES=4096;-Wall;-Werror")

# --- P3: Muse wifi_mgr.h (upstream header, unchanged) implemented on BL wl80211 ---
# hl_wifi_mgr.c = upstream behaviour on a small platform seam; hl_wifi_bl.c = that seam on wifi_mgmr.
# Upstream main/wifi_mgr.c is ESP-IDF only and is NOT compiled. Host test: tests_host/test_wifi_p3.c.
set(HL_P3_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_wifi_mgr.c
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_wifi_bl.c
    ${CMAKE_CURRENT_SOURCE_DIR}/p3_selftest/p3_wifi_cmd.c
)
target_sources(app PRIVATE ${HL_P3_SRCS})
# -Wextra is checked on the host build (tests_host); on target it trips over SDK headers (bflb_common.h unused
# params) and the SDK SHELL_CMD_EXPORT_ALIAS cast, which are not ours.
set_source_files_properties(${HL_P3_SRCS} PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include;${CMAKE_CURRENT_SOURCE_DIR}/muse"
    COMPILE_OPTIONS "-std=gnu11;-include;sdkconfig.h;-Wall;-Werror")

# --- P4.2: Muse ble_server.h (upstream header, unchanged) on the Bouffalo blestack ---
# hl_ble_server.c = upstream ble_server.c logic on a small seam (port/include/hl_ble_plat.h);
# hl_ble_bl.c = that seam on blestack + m2s1 controller; hl_link_pairing_stub.c = P4 placeholder (P5 replaces).
# Host test: tests_host/test_ble_p4.c. BLE starts only on `hl_ble on`.
set(HL_P4_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_ble_server.c
    ${CMAKE_CURRENT_SOURCE_DIR}/muse/link_pairing.c
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_link_app.c
    ${CMAKE_CURRENT_SOURCE_DIR}/p4_selftest/p4_ble_cmd.c
    ${CMAKE_CURRENT_SOURCE_DIR}/muse/vm_api.c
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_http_client.c
)
# P5.1: muse/link_pairing.c is upstream byte-identical (community pairing; shims in port/include);
# port/hl_link_app.c = upstream app.c setup/confirm logic; it replaces the P4 hl_link_pairing_stub.c.
target_sources(app PRIVATE ${HL_P4_SRCS})
set_source_files_properties(${HL_P4_SRCS} PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include;${CMAKE_CURRENT_SOURCE_DIR}/muse;${CMAKE_CURRENT_SOURCE_DIR}/homelink616"
    COMPILE_OPTIONS "-std=gnu11;-include;sdkconfig.h;-Wall;-Werror")
# The blestack side sees only hl_ble_plat.h from port/include (no ESP shims needed there).
target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_ble_bl.c)
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/port/hl_ble_bl.c PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include"
    COMPILE_OPTIONS "-Wall;-Werror")
# P5.2: HTTP/TLS transport seam on the SDK https_wrapper (sees SDK headers only, like hl_ble_bl.c).
target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_http_bl.c)
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/port/hl_http_bl.c PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include"
    COMPILE_OPTIONS "-Wall;-Werror")
# libatomic helper missing from the toolchain (__atomic_exchange_1 for upstream's atomic_bool); no LTO.
target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_atomic.c)
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/port/hl_atomic.c PROPERTIES
    COMPILE_OPTIONS "-fno-lto;-Wall;-Werror")

# --- P5.3: upstream Noise control session (muse/noise_control.cpp + noise_tunnel.cpp, byte-identical) ---
# Shims: port/include (esp_tls.h on port/hl_esp_tls.c = mbedTLS + lwIP; esp_app_desc.h; aligned heap_caps),
# port/include_noise/.../PsaCryptoBackend.h = alias to the vendored MbedtlsCryptoBackend (SDK mbedTLS has no PSA),
# port/include/hl_idf_task_bytes.h force-included: ESP-IDF xTaskCreate stack is bytes, FreeRTOS takes words;
# P5.4.2 routes it through hl_task_create_guarded() (OCRAM check) - noise_control.cpp itself stays byte-identical.
# CONFIG_HOMEHUB_TUNNEL / CONFIG_MUSE_ENABLED / CONFIG_SPIRAM stay undefined (control session only, upstream's
# no-PSRAM "small" sizing is NOT selected because that also needs MUSE_ENABLED: buffers are the 12/16 KB set).
set(HL_P53_CXX_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/muse/noise_control.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/muse/noise_tunnel.cpp
)
target_sources(app PRIVATE ${HL_P53_CXX_SRCS})
set_source_files_properties(${HL_P53_CXX_SRCS} PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include_noise;${CMAKE_CURRENT_SOURCE_DIR}/port/include;${CMAKE_CURRENT_SOURCE_DIR}/muse;${NOISE_DIR}/include"
    COMPILE_OPTIONS "-std=gnu++17;-fno-threadsafe-statics;-fno-exceptions;-fno-rtti;-include;sdkconfig.h;-include;hl_idf_task_bytes.h;-Wall;-Werror")
set(HL_P53_C_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_ota_stub.c
)
target_sources(app PRIVATE ${HL_P53_C_SRCS})
set_source_files_properties(${HL_P53_C_SRCS} PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include;${CMAKE_CURRENT_SOURCE_DIR}/muse"
    COMPILE_OPTIONS "-std=gnu11;-Wall;-Werror")
# esp_tls on mbedTLS/lwIP + resilient connect (hl_net: per-address timeout, public-DNS fallback, DNS codec)
# + hl_net shell diagnostics: see only esp_tls.h/esp_err.h/hl_net.h/hl_dns.h from port/include plus SDK headers.
set(HL_P54_NET_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_esp_tls.c
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_net.c
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_dns.c
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_net_cmd.c
)
target_sources(app PRIVATE ${HL_P54_NET_SRCS})
set_source_files_properties(${HL_P54_NET_SRCS} PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include"
    COMPILE_OPTIONS "-Wall;-Werror")
# P5.4.1: OCRAM-aware task-stack check + vApplicationMallocFailedHook override (log + reset instead of abort hang).
# Strong symbol replaces the SDK's weak one in components/os/freertos/freertos_port.c; SDK left untouched.
target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_heap_guard.c)
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/port/hl_heap_guard.c PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include"
    COMPILE_OPTIONS "-Wall;-Werror")
# p6.2: SDK 2.3.34+ heap_3.c pins pvPortMalloc to OCRAM; wrap it to kmalloc(MM_FLAG_HEAP_ANY) = OCRAM then WRAM (the
# 2.3.33 behaviour; confirmed acceptable by Bouffalo). SDK untouched. Guard model: hl_heap_guard.c.
target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_freertos_heap.c)
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/port/hl_freertos_heap.c PROPERTIES
    COMPILE_OPTIONS "-Wall;-Werror")
sdk_add_link_options(-Wl,--wrap=pvPortMalloc)
# p7.5 (PSRAM builds): lwIP NAPT table in PSRAM (wrap mem_calloc/mem_free); with HL_PSMALLOC=1 large plain mallocs
# prefer PSRAM too (wrap kmalloc). SDK untouched. See port/hl_psram_mem.c.
if(CONFIG_PSRAM)
    target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_psram_mem.c)
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/port/hl_psram_mem.c PROPERTIES
        INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include"
        COMPILE_OPTIONS "-Wall;-Werror")
    sdk_add_link_options(-Wl,--wrap=mem_calloc -Wl,--wrap=mem_free)
    if(CONFIG_HL_PSMALLOC)
        sdk_add_link_options(-Wl,--wrap=kmalloc)
    endif()
endif()
# P7: the PSRAM (B1) build reports its own version so a board log / BLE get_version / cloud register tells it apart
# from the A2 build, which keeps the p6.3 strings unchanged (build_p7_0n == p6.3).
# P7.3 (B1 product path): PSRAM build without HL_TUNDBG = home-network tunnel + device.discover.
# muse/tunnel_netif.c = upstream + patches/0002 (as in the P7.2 harness build, but fed by the real noise_tunnel.cpp);
# muse/net_discovery.c = upstream byte-identical (esp_netif shim: -DHL_ESP_NETIF_FULL). The switches
# CONFIG_SPIRAM / CONFIG_HOMEHUB_TUNNEL come from port/include/sdkconfig.h.
if(CONFIG_PSRAM AND NOT CONFIG_HL_TUNDBG)
    set(HL_P73_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/muse/tunnel_netif.c)
    target_sources(app PRIVATE ${HL_P73_SRCS})
    set_source_files_properties(${HL_P73_SRCS} PROPERTIES
        INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include;${CMAKE_CURRENT_SOURCE_DIR}/muse"
        COMPILE_OPTIONS "-std=gnu11;-include;sdkconfig.h;-include;hl_tunnel_port.h;-Wall;-Werror")
    set(HL_P73_DISC_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/muse/net_discovery.c)
    target_sources(app PRIVATE ${HL_P73_DISC_SRCS})
    set_source_files_properties(${HL_P73_DISC_SRCS} PROPERTIES
        INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include;${CMAKE_CURRENT_SOURCE_DIR}/muse"
        COMPILE_OPTIONS "-std=gnu11;-include;sdkconfig.h;-DHL_ESP_NETIF_FULL;-Wall;-Werror")
    if(CONFIG_HL_VMTEST)
        target_compile_definitions(app PRIVATE HL_VMTEST=1 HL_FW_VERSION="homelink616-p7.4a-vmtest" HL_FW_VERSION_STR="homelink616-p7.4a-vmtest")
    elseif(CONFIG_HL_PSMALLOC)
        target_compile_definitions(app PRIVATE HL_FW_VERSION="homelink616-0.9.0-rc2" HL_FW_VERSION_STR="homelink616-0.9.0-rc2")
    else()
        target_compile_definitions(app PRIVATE HL_FW_VERSION="homelink616-0.9.0-rc2-nopsmalloc" HL_FW_VERSION_STR="homelink616-0.9.0-rc2-nopsmalloc")
    endif()
elseif(CONFIG_PSRAM AND CONFIG_HL_TUNDBG)
    target_compile_definitions(app PRIVATE HL_FW_VERSION="homelink616-p7.2c-tundbg-b1" HL_FW_VERSION_STR="homelink616-p7.2c-tundbg-b1")
endif()
# P7.2 TEST ONLY (`make ... HL_TUNDBG=1`): tunnel data plane without the cloud. muse/tunnel_netif.c = upstream +
# muse/patches/0002 (hl_tunnel_port.h maps the NAPT call and the task stack units); port/hl_tun_dbg.c takes the place
# of the Noise tunnel stream through --wrap, so noise_tunnel.cpp is untouched and unused on this path.
# The product wiring (CONFIG_HOMEHUB_TUNNEL in app/noise_control) is P7.3 and does not use these wraps.
if(CONFIG_HL_TUNDBG)
    set(HL_P72_TUN_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/muse/tunnel_netif.c)
    target_sources(app PRIVATE ${HL_P72_TUN_SRCS})
    set_source_files_properties(${HL_P72_TUN_SRCS} PROPERTIES
        INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include;${CMAKE_CURRENT_SOURCE_DIR}/muse"
        COMPILE_OPTIONS "-std=gnu11;-include;sdkconfig.h;-include;hl_tunnel_port.h;-Wall;-Werror")
    set(HL_P72_DBG_SRCS
        ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_tun_dbg.c
        ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_tun_pkt.c
    )
    target_sources(app PRIVATE ${HL_P72_DBG_SRCS})
    set_source_files_properties(${HL_P72_DBG_SRCS} PROPERTIES
        INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include;${CMAKE_CURRENT_SOURCE_DIR}/muse"
        COMPILE_OPTIONS "-std=gnu11;-Wall;-Werror")
    sdk_add_link_options(-Wl,--wrap=noise_tunnel_set_packet_cb -Wl,--wrap=noise_tunnel_acquire_batch
                         -Wl,--wrap=noise_tunnel_commit_batch -Wl,--wrap=noise_tunnel_abort_batch)
    if(NOT CONFIG_PSRAM)
        target_compile_definitions(app PRIVATE HL_FW_VERSION="homelink616-p7.2a-tundbg" HL_FW_VERSION_STR="homelink616-p7.2a-tundbg")
    endif()
endif()
# p6.2 TEST ONLY (remove for production): `hl_heap [task bytes]` shows per-heap free/largest and where a probe stack lands.
target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_heap_cmd.c)
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/port/hl_heap_cmd.c PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include"
    COMPILE_OPTIONS "-Wall;-Werror")

# P6: upstream led_status.h / button.h (muse/, byte-identical) on one UI task + PWM status LED.
# hl_ui_logic.c = upstream led_task colours + button_task classification as pure functions (host-checked against the
# upstream sources: tests_host/ui_p6); hl_ui.c = task, PWM output, test shell; hl_io.c starts it at boot.
set(HL_P6_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_ui.c
    ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_ui_logic.c
    ${CMAKE_CURRENT_SOURCE_DIR}/hl_io.c
)
target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_ui.c ${CMAKE_CURRENT_SOURCE_DIR}/port/hl_ui_logic.c)
set_source_files_properties(${HL_P6_SRCS} PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/port/include;${CMAKE_CURRENT_SOURCE_DIR}/muse;${CMAKE_CURRENT_SOURCE_DIR}/homelink616"
    COMPILE_OPTIONS "-std=gnu11;-Wall;-Werror")

sdk_set_main_file(main.c)

project(homelink616)

