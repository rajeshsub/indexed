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
    test_HelperControl.cpp
    test_HelperLocator.cpp
    test_RootsDiff.cpp
    test_SafePath.cpp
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

function(indexed_add_qtest_executable name)
    add_executable(${name} ${name}.cpp)
    set_target_properties(${name} PROPERTIES AUTOMOC ON)
    target_link_libraries(${name} PRIVATE indexed_ui_widgets Qt6::Test)
    indexed_enable_warnings(${name})
endfunction()

function(indexed_add_qtest name)
    indexed_add_qtest_executable(${name})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endfunction()

indexed_add_qtest(test_PathText)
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

# test_MainWindow takes longest by far, so each of its test functions is a ctest test of its own
# and they run side by side (ctest --parallel). The names are read from the source, so a new
# function needs nothing here.
indexed_add_qtest_executable(test_MainWindow)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS test_MainWindow.cpp)
file(READ test_MainWindow.cpp main_window_source)
string(REGEX MATCHALL "private slots:" main_window_sections "${main_window_source}")
list(LENGTH main_window_sections main_window_section_count)
string(REGEX MATCH "private slots:[^}]*private:" main_window_slots "${main_window_source}")
string(REGEX MATCHALL "void [A-Za-z0-9_]+\\(\\)" main_window_tests "${main_window_slots}")
if(NOT main_window_section_count EQUAL 1 OR NOT main_window_tests)
    message(FATAL_ERROR "test_MainWindow.cpp needs exactly one `private slots:` section, followed by `private:`")
endif()
foreach(declaration IN LISTS main_window_tests)
    string(REGEX REPLACE "void (.*)\\(\\)" "\\1" function "${declaration}")
    if(function MATCHES "^(init|cleanup|initTestCase|cleanupTestCase)$")
        continue()
    endif()
    add_test(NAME test_MainWindow.${function} COMMAND test_MainWindow ${function})
    set_tests_properties(test_MainWindow.${function} PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 600)
endforeach()
# It times the UI thread, so nothing may run beside it.
set_tests_properties(test_MainWindow.uiNeverBlocksForMoreThan100Ms PROPERTIES RUN_SERIAL TRUE)
