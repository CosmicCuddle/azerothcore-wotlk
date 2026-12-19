# CosmicCuddle: explicit, non-installed Character Services development tests.
# This directory is never loaded by an ordinary configure.
if(NOT TARGET database OR NOT TARGET common OR NOT TARGET mysql)
  message(FATAL_ERROR "Alt progression tests require configured Core database/common/mysql targets")
endif()
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" OR NOT UNIX)
  message(FATAL_ERROR "This isolated test package currently supports Linux GCC/Clang")
endif()
foreach(required ALT_PROGRESSION_IP_SOURCE ALT_PROGRESSION_CS_SOURCE)
  if(NOT IS_ABSOLUTE "${${required}}" OR NOT IS_DIRECTORY "${${required}}")
    message(FATAL_ERROR "${required} must be an absolute isolated checkout directory")
  endif()
endforeach()

# Source paths are explicit; no clone, automatic test execution, install,
# updater SQL, owner database connection, or worldserver target dependency.
function(alt_progression_test name source needs_database)
  if(NOT EXISTS "${source}")
    message(FATAL_ERROR "Missing matched test source: ${source}")
  endif()
  add_executable(${name} EXCLUDE_FROM_ALL "${source}")
  target_compile_features(${name} PRIVATE cxx_std_20)
  # Many deferred tests use assert, including side-effecting expressions.
  target_compile_options(${name} PRIVATE -UNDEBUG)
  set_target_properties(${name} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/alt-progression-tests")
  if(needs_database)
    target_link_libraries(${name} PRIVATE database mysql acore-core-interface)
    target_include_directories(${name} PRIVATE
      "${ALT_PROGRESSION_IP_SOURCE}/src"
      "${ALT_PROGRESSION_IP_SOURCE}/tests/db_harness")
  else()
    target_link_libraries(${name} PRIVATE threads)
  endif()
endfunction()

foreach(name character_write_ordering ordered_character_transaction_dispatcher character_session_leases)
  alt_progression_test(alt_${name} "${CMAKE_CURRENT_LIST_DIR}/${name}.cpp" FALSE)
endforeach()
foreach(name alt_purchase_contract alt_purchase_readback alt_tariff_policy alt_travel_policy)
  alt_progression_test(${name} "${ALT_PROGRESSION_IP_SOURCE}/tests/${name}.cpp" FALSE)
endforeach()
alt_progression_test(alt_reference_policy
  "${ALT_PROGRESSION_CS_SOURCE}/tests/character_services_alt_reference_policy.cpp" FALSE)
foreach(name test_rep_capital_classic_grey test_rep_capital_grey_exceptions test_rep_capital_only)
  alt_progression_test(${name} "${ALT_PROGRESSION_IP_SOURCE}/tests/${name}.cpp" FALSE)
  target_include_directories(${name} PRIVATE "${ALT_PROGRESSION_IP_SOURCE}/src")
endforeach()
add_custom_target(alt_progression_policy_build DEPENDS
  alt_character_write_ordering alt_ordered_character_transaction_dispatcher alt_character_session_leases
  alt_purchase_contract alt_purchase_readback alt_tariff_policy alt_travel_policy alt_reference_policy
  test_rep_capital_classic_grey test_rep_capital_grey_exceptions test_rep_capital_only)

alt_progression_test(alt_checked_transaction
  "${CMAKE_CURRENT_LIST_DIR}/checked_transaction_harness.cpp" TRUE)
foreach(name alt_session_lease_harness alt_leased_purchase_lifecycle_harness alt_leased_restart_harness)
  alt_progression_test(${name} "${ALT_PROGRESSION_IP_SOURCE}/tests/db_harness/${name}.cpp" TRUE)
endforeach()
alt_progression_test(alt_bound_login_snapshot_harness
  "${CMAKE_CURRENT_LIST_DIR}/bound_login_snapshot_harness.cpp" TRUE)
alt_progression_test(alt_stopped_realm_recovery_candidate
  "${CMAKE_CURRENT_LIST_DIR}/stopped_realm_recovery_candidate.cpp" TRUE)
add_custom_target(alt_progression_db_build DEPENDS alt_checked_transaction
  alt_session_lease_harness alt_leased_purchase_lifecycle_harness alt_leased_restart_harness
  alt_bound_login_snapshot_harness alt_stopped_realm_recovery_candidate)

# DEV-01 isolated writer-fence candidate; not part of ordinary targets.
alt_progression_test(alt_character_write_fence "${CMAKE_CURRENT_LIST_DIR}/character_write_fence.cpp" FALSE)
add_dependencies(alt_progression_policy_build alt_character_write_fence)
alt_progression_test(alt_character_write_fence_harness "${CMAKE_CURRENT_LIST_DIR}/character_write_fence_harness.cpp" TRUE)
target_include_directories(alt_character_write_fence_harness PRIVATE "${CMAKE_SOURCE_DIR}/src/server/database/Database")
