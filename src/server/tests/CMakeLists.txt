find_package(GTest REQUIRED)
include(GoogleTest)

add_executable(dswt-unit-tests
    unit/admission_test.cpp
    unit/gts_record_test.cpp
    unit/config_test.cpp
    unit/connectivity_service_test.cpp
    unit/friend_room_test.cpp
    unit/game_variant_test.cpp
    unit/http_request_handler_test.cpp
    unit/wal_archive_barrier_test.cpp)
target_sources(dswt-unit-tests PRIVATE unit/telemetry_test.cpp)
target_include_directories(dswt-unit-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_link_libraries(dswt-unit-tests PRIVATE PostgreSQL::PostgreSQL dswt_trading dswt_ledger dswt_server dswt_admission dswt_telemetry GTest::gtest_main)
target_compile_options(dswt-unit-tests PRIVATE -Wall -Wextra -Wpedantic)
gtest_discover_tests(dswt-unit-tests TEST_PREFIX "unit." PROPERTIES LABELS "unit")

add_executable(dswt-legality-tests unit/legality_client_test.cpp)
target_link_libraries(dswt-legality-tests PRIVATE dswt_legality dswt_protocol GTest::gtest_main)
target_compile_options(dswt-legality-tests PRIVATE -Wall -Wextra -Wpedantic)
gtest_discover_tests(dswt-legality-tests TEST_PREFIX "unit." PROPERTIES LABELS "unit" TIMEOUT 10)

add_executable(dswt-wfc-tests unit/wfc_wire_test.cpp)
target_include_directories(dswt-wfc-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_link_libraries(dswt-wfc-tests PRIVATE dswt_wfc GTest::gtest_main)
target_compile_options(dswt-wfc-tests PRIVATE -Wall -Wextra -Wpedantic)
gtest_discover_tests(dswt-wfc-tests TEST_PREFIX "unit." PROPERTIES LABELS "unit" TIMEOUT 10)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME integration.wfc
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/integration/test_wfc.py"
        $<TARGET_FILE:dswt-wfc> $<TARGET_FILE:dswt-ledger> "${CMAKE_CURRENT_SOURCE_DIR}/../migrations")
add_test(NAME integration.wfc_friends
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/integration/test_wfc_friends.py"
        $<TARGET_FILE:dswt-wfc> $<TARGET_FILE:dswt-ledger> "${CMAKE_CURRENT_SOURCE_DIR}/../migrations")
set_tests_properties(integration.wfc integration.wfc_friends PROPERTIES TIMEOUT 90 LABELS "integration")
foreach(module IN ITEMS test_http_gateway test_backend test_malformed_requests)
    add_test(NAME integration.${module}
        COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/integration/run_tests.py"
            $<TARGET_FILE:dswt-server> ${module})
    set_tests_properties(integration.${module} PROPERTIES TIMEOUT 30 LABELS "integration")
endforeach()

add_executable(dswt-identity-tests integration/identity_test.cpp)
target_include_directories(dswt-identity-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_link_libraries(dswt-identity-tests PRIVATE dswt_ledger PostgreSQL::PostgreSQL GTest::gtest_main)
target_compile_options(dswt-identity-tests PRIVATE -Wall -Wextra -Wpedantic)

add_executable(dswt-gts-tests integration/gts_test.cpp)
target_include_directories(dswt-gts-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_link_libraries(dswt-gts-tests PRIVATE dswt_ledger PostgreSQL::PostgreSQL GTest::gtest_main)
target_compile_options(dswt-gts-tests PRIVATE -Wall -Wextra -Wpedantic)

add_test(NAME integration.gts
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/integration/test_gts.py"
        $<TARGET_FILE:dswt-ledger> "${CMAKE_CURRENT_SOURCE_DIR}/../migrations" $<TARGET_FILE:dswt-gts-tests>)
set_tests_properties(integration.gts PROPERTIES TIMEOUT 60 LABELS "integration")

set(ledger_test_command Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/integration/test_ledger.py"
        $<TARGET_FILE:dswt-ledger> "${CMAKE_CURRENT_SOURCE_DIR}/../migrations"
        $<TARGET_FILE:dswt-identity-tests>
        $<TARGET_FILE:dswt-trade-tests>
        $<TARGET_FILE:dswt-matcher-tests>
        $<TARGET_FILE:dswt-server>
        $<TARGET_FILE:dswt-backend>
        $<TARGET_FILE:dswt-gateway-fixture>)
add_test(NAME integration.friend_trade COMMAND ${ledger_test_command} --suite friend)
add_test(NAME integration.ledger COMMAND ${ledger_test_command} --suite ledger)
add_test(NAME integration.visit COMMAND ${ledger_test_command} --suite visit)
set_tests_properties(integration.friend_trade PROPERTIES TIMEOUT 60 LABELS "integration")
set_tests_properties(integration.visit PROPERTIES TIMEOUT 120 LABELS "integration")
set_tests_properties(integration.ledger PROPERTIES TIMEOUT 180 LABELS "integration")

add_executable(dswt-barrier-probe integration/barrier_probe.cpp)
target_link_libraries(dswt-barrier-probe PRIVATE dswt_server PostgreSQL::PostgreSQL)
target_compile_options(dswt-barrier-probe PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME integration.wal_archive_barrier
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/integration/test_wal_archive_barrier.py"
        $<TARGET_FILE:dswt-barrier-probe> "${CMAKE_CURRENT_SOURCE_DIR}/../wal-archive.sh")
set_tests_properties(integration.wal_archive_barrier PROPERTIES TIMEOUT 240 LABELS "integration")

add_test(NAME integration.matcher_process
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/integration/test_matcher_process.py"
        $<TARGET_FILE:dswt-matcher>)
set_tests_properties(integration.matcher_process PROPERTIES TIMEOUT 30 LABELS "integration")

add_executable(dswt-trade-tests integration/trade_test.cpp)
target_include_directories(dswt-trade-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_link_libraries(dswt-trade-tests PRIVATE dswt_trading dswt_ledger PostgreSQL::PostgreSQL GTest::gtest)
target_compile_options(dswt-trade-tests PRIVATE -Wall -Wextra -Wpedantic)

add_executable(dswt-matcher-tests integration/matcher_test.cpp)
target_include_directories(dswt-matcher-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_link_libraries(dswt-matcher-tests PRIVATE dswt_trading dswt_ledger PostgreSQL::PostgreSQL GTest::gtest)
target_compile_options(dswt-matcher-tests PRIVATE -Wall -Wextra -Wpedantic)

add_executable(dswt-gateway-fixture integration/gateway_fixture.cpp)
target_include_directories(dswt-gateway-fixture PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_link_libraries(dswt-gateway-fixture PRIVATE dswt_trading Boost::system Threads::Threads)
target_compile_options(dswt-gateway-fixture PRIVATE -Wall -Wextra -Wpedantic)

# A strict-legality backend/matcher for disposable ROM acceptance only. The final
# service image does not copy this executable or expose its local test barrier.
add_executable(dswt-device-fixture integration/device_fixture.cpp)
target_include_directories(dswt-device-fixture PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_link_libraries(dswt-device-fixture PRIVATE dswt_trading dswt_server PostgreSQL::PostgreSQL)
target_compile_options(dswt-device-fixture PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME integration.device_fixture_refuses_unconfigured_start
    COMMAND ${CMAKE_COMMAND} -E env --unset=DSWT_DISPOSABLE_DEVICE_TEST
        $<TARGET_FILE:dswt-device-fixture>)
set_tests_properties(integration.device_fixture_refuses_unconfigured_start
    PROPERTIES WILL_FAIL TRUE TIMEOUT 10 LABELS "integration")

add_executable(dswt-device-matcher-tests integration/device_matcher_test.cpp)
target_link_libraries(dswt-device-matcher-tests PRIVATE dswt_trading dswt_protocol OpenSSL::Crypto GTest::gtest_main)
gtest_discover_tests(dswt-device-matcher-tests TEST_PREFIX "integration." PROPERTIES TIMEOUT 15 LABELS "integration")
add_test(NAME integration.device_fixture_connection_guards
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/integration/test_device_fixture.py"
        $<TARGET_FILE:dswt-device-fixture>)
set_tests_properties(integration.device_fixture_connection_guards PROPERTIES TIMEOUT 15 LABELS "integration")

target_sources(dswt-unit-tests PRIVATE unit/gts_codec_test.cpp unit/gts_gateway_test.cpp)
target_link_libraries(dswt-unit-tests PRIVATE dswt_gts_wire)
add_executable(dswt-gts-validator-fixture integration/gts_validator.cpp)
target_link_libraries(dswt-gts-validator-fixture PRIVATE dswt_protocol dswt_legality)
add_test(NAME integration.gts_http
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/integration/test_gts_http.py"
        $<TARGET_FILE:dswt-ledger> "${CMAKE_CURRENT_SOURCE_DIR}/../migrations"
        $<TARGET_FILE:dswt-gts> $<TARGET_FILE:dswt-backend> $<TARGET_FILE:dswt-gts-validator-fixture> $<TARGET_FILE:dswt-wfc>)
set_tests_properties(integration.gts_http PROPERTIES TIMEOUT 180 LABELS "integration")

add_executable(dswt-dns-tests unit/dns_protocol_test.cpp)
target_include_directories(dswt-dns-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_link_libraries(dswt-dns-tests PRIVATE dswt_dns GTest::gtest_main)
target_compile_options(dswt-dns-tests PRIVATE -Wall -Wextra -Wpedantic)
gtest_discover_tests(dswt-dns-tests TEST_PREFIX "unit." PROPERTIES LABELS "unit" TIMEOUT 10)
add_test(NAME integration.dns
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/integration/test_dns.py" $<TARGET_FILE:dswt-dns>)
set_tests_properties(integration.dns PROPERTIES TIMEOUT 60 LABELS "integration")

add_executable(dswt-match-tests unit/match_protocol_test.cpp)
target_link_libraries(dswt-match-tests PRIVATE dswt_match_protocol GTest::gtest_main)
target_include_directories(dswt-match-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_compile_options(dswt-match-tests PRIVATE -Wall -Wextra -Wpedantic)
gtest_discover_tests(dswt-match-tests TEST_PREFIX "unit." PROPERTIES LABELS "unit")
add_test(NAME integration.match
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/integration/test_match.py" $<TARGET_FILE:dswt-match>)
set_tests_properties(integration.match PROPERTIES TIMEOUT 45 LABELS "integration")
