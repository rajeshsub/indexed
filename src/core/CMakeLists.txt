# M3+ adds settings/, platform/ subdirectory sources here.
add_library(indexed_core STATIC
    Version.h
    Version.cpp
    indexer/IFileSystemScanner.h
    indexer/IChangeMonitor.h
    indexer/FanotifyMonitor.h
    indexer/FanotifyMonitor.cpp
    indexer/InotifyWatcher.h
    indexer/InotifyWatcher.cpp
    indexer/InotifyWatchBudget.h
    indexer/InotifyWatchBudget.cpp
    indexer/MonitorScope.h
    indexer/MonitorScope.cpp
    indexer/ReindexSchedule.h
    indexer/ReindexSchedule.cpp
    indexer/Indexer.h
    indexer/Indexer.cpp
    indexer/StatusFile.h
    indexer/StatusFile.cpp
    indexer/SaveThrottle.h
    indexer/SaveThrottle.cpp
    indexer/IndexService.h
    indexer/IndexService.cpp
    settings/RootsDiff.h
    settings/RootsDiff.cpp
    indexer/WalkScanner.h
    indexer/WalkScanner.cpp
    storage/EntryMeta.h
    storage/IIndexStore.h
    storage/IndexPool.h
    storage/IndexPool.cpp
    storage/IndexStore.h
    storage/IndexStore.cpp
    storage/Crc32.h
    storage/Crc32.cpp
    storage/IndexSerializer.h
    storage/IndexSerializer.cpp
    search/ISearchEngine.h
    search/TokenMatcher.h
    search/TokenMatcher.cpp
    search/SimdSearch.h
    search/SimdSearch.cpp
    search/SimdSearchSse42.cpp
    search/SimdSearchAvx2.cpp
    search/SearchEngine.h
    search/SearchEngine.cpp
    platform/MountEnumerator.h
    platform/MountEnumerator.cpp
    platform/Elevation.h
    platform/Elevation.cpp
    platform/WalkBoundary.h
    platform/WalkBoundary.cpp
    platform/HelperLocator.h
    platform/HelperLocator.cpp
    platform/HelperControl.h
    platform/HelperControl.cpp
    platform/SafePath.h
    platform/SafePath.cpp
    settings/IniFile.h
    settings/IniFile.cpp
    settings/PathUtils.h
    settings/PathUtils.cpp
    settings/Settings.h
    settings/Settings.cpp
    settings/HelperSettings.h
    settings/HelperSettings.cpp
    settings/Logger.h
    settings/Logger.cpp
)

set_source_files_properties(search/SimdSearchSse42.cpp PROPERTIES COMPILE_OPTIONS "-msse4.2")
set_source_files_properties(search/SimdSearchAvx2.cpp PROPERTIES COMPILE_OPTIONS "-mavx2")

target_include_directories(indexed_core
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(indexed_core
    PUBLIC
        re2::re2
        absl::flat_hash_map
        absl::hash
        utf8proc
        PkgConfig::BLKID
)

target_compile_definitions(indexed_core PRIVATE
    INDEXED_HELPER_INSTALL_PATH="${INDEXED_HELPER_PATH}"
)

indexed_enable_warnings(indexed_core)
