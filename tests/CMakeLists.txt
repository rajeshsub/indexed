# M3+ adds test_SearchEngine, test_WalkScanner, test_Indexer, test_Settings,
# test_MountEnumerator, test_PathUtils, test_Elevation, and tests/mocks/ here.
add_executable(indexed_tests
    test_main.cpp
    test_Scaffold.cpp
    test_IndexPool.cpp
    test_IndexStore.cpp
    test_IndexSerializer.cpp
    test_TokenMatcher.cpp
    test_SimdSearch.cpp
    test_SearchEngine.cpp
    test_Indexer.cpp
    test_StatusFile.cpp
    test_SaveThrottle.cpp
    test_GapProbe.cpp
    test_IndexService.cpp
    test_WalkScanner.cpp
    test_WalkBoundary.cpp
    test_InotifyWatcher.cpp
    test_InotifyWatchBudget.cpp
    test_MonitorScope.cpp
    test_ReindexSchedule.cpp
    test_FanotifyMonitor.cpp
    test_Elevation.cpp
    test_HelperLocator.cpp
    test_HelperElevated.cpp
    test_MountEnumerator.cpp
    test_IniFile.cpp
    test_Settings.cpp
    test_HelperSettings.cpp
    test_Logger.cpp
    test_PathUtils.cpp
    test_DisplayFormat.cpp
    test_DisplayEntry.cpp
    test_StatusText.cpp
)

target_link_libraries(indexed_tests
    PRIVATE
        indexed_core
        indexed_ui_core
        GTest::gtest
        GTest::gmock
)

indexed_enable_warnings(indexed_tests)
target_compile_definitions(indexed_tests PRIVATE
    INDEXED_POLICY_FILE="${CMAKE_BINARY_DIR}/src/helper/org.indexed.helper.policy"
    INDEXED_HELPER_BINARY="$<TARGET_FILE:indexed-helper>"
)
add_dependencies(indexed_tests indexed-helper)

# GCC 16 (verified: false positive is absent under -O0/debug, only appears at
# -O2/-O3) misattributes a heap-vector temporary's destructor inside WaitFor's
# inlined lambda predicates as freeing a non-heap pointer with a nonzero
# offset -- there is no double free/corruption here (ASAN and the debug
# build are both clean); this is GCC bug-tracker territory, not our code.
# Narrowly downgraded to non-fatal for this one file rather than -Werror'd
# project-wide, per CLAUDE.md's false-positive suppression policy.
set_source_files_properties(test_InotifyWatcher.cpp PROPERTIES
    COMPILE_OPTIONS "-Wno-error=free-nonheap-object"
)

include(GoogleTest)
gtest_discover_tests(indexed_tests DISCOVERY_TIMEOUT 30)

# tools/deps_inventory.py, which guards the dependency pins (docs/adr/0004).
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME deps_inventory
         COMMAND ${Python3_EXECUTABLE} -B -m unittest discover -s ${CMAKE_CURRENT_SOURCE_DIR}/tools)

# ---------- QTest widget tests (headless via QT_QPA_PLATFORM=offscreen) ----------
# Qt6 imported targets found by src/ui/CMakeLists.txt aren't visible across
# sibling add_subdirectory() scopes -- re-find here. Each test class uses
# Q_OBJECT/slots, so AUTOMOC is enabled per target.
find_package(Qt6 REQUIRED COMPONENTS Test)

function(indexed_add_qtest name)
    add_executable(${name} ${name}.cpp)
    set_target_properties(${name} PROPERTIES AUTOMOC ON)
    target_link_libraries(${name} PRIVATE indexed_ui_widgets Qt6::Test)
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    indexed_enable_warnings(${name})
endfunction()

indexed_add_qtest(test_ResultModel)
indexed_add_qtest(test_ResultView)
indexed_add_qtest(test_SearchCoordinator)
indexed_add_qtest(test_SearchLineEdit)
indexed_add_qtest(test_FirstRunDialog)
indexed_add_qtest(test_SettingsDialog)
indexed_add_qtest(test_IndexFileWatcher)
indexed_add_qtest(test_UiStallDetector)
indexed_add_qtest(test_AppIdentity)
target_compile_definitions(test_AppIdentity PRIVATE INDEXED_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
indexed_add_qtest(test_MainWindow)
set_tests_properties(test_MainWindow PROPERTIES TIMEOUT 600)
