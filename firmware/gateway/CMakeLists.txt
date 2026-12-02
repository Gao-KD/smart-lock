# C gateway firmware (nRF52832 + W5500 board, see docs/gateway/nrf52-w5500.md):
# portable core, a PC port against blesim + the platform, and unit tests.
add_library(gw_core STATIC
    core/gw.c
    core/gw_json.c
    core/mqtt.c
    core/outbox.c
    core/gw_app.c
)
target_include_directories(gw_core PUBLIC core)
target_link_libraries(gw_core PUBLIC slp)
target_compile_options(gw_core PRIVATE -Wall -Wextra -Werror)

if(UNIX)
    add_executable(gw_host port/host/gw_host.c ../lock/port/sim/sim_net.c)
    target_include_directories(gw_host PRIVATE ../lock/port/sim)
    target_link_libraries(gw_host PRIVATE gw_core slp_crypto_host)
    target_compile_options(gw_host PRIVATE -Wall -Wextra -Werror)
endif()

if(SMARTLOCK_BUILD_TESTS)
    add_executable(gw_tests tests/test_gw.c)
    target_include_directories(gw_tests PRIVATE ${CMAKE_SOURCE_DIR}/common/slp/tests)
    target_link_libraries(gw_tests PRIVATE gw_core slp_crypto_host)
    target_compile_options(gw_tests PRIVATE -Wall -Wextra -Werror)
    add_test(NAME gw_tests COMMAND gw_tests)
endif()
