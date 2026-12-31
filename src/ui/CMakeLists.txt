# M4 adds MainWindow, resources.qrc to the `indexed` executable below, and
# ResultModel, ResultView, SearchLineEdit, FirstRunDialog, SettingsDialog to
# the indexed_ui_widgets library below.
find_package(Qt6 REQUIRED COMPONENTS Widgets DBus Test)

qt_standard_project_setup()

# Qt-free presentation logic (DisplayEntry/DisplayFormat and friends), split
# out so it's unit-testable with plain gtest -- no QApplication required --
# and so tests/ can link it without pulling in Qt widgets.
add_library(indexed_ui_core STATIC
    DisplayEntry.h
    DisplayEntry.cpp
    DisplayFormat.h
    DisplayFormat.cpp
    StatusText.h
    StatusText.cpp
)

target_include_directories(indexed_ui_core
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(indexed_ui_core
    PUBLIC indexed_core
)

indexed_enable_warnings(indexed_ui_core)

# Qt widget classes (ResultModel, ResultView, SearchLineEdit, FirstRunDialog,
# SettingsDialog -- everything except MainWindow/main.cpp). Split into its own
# library, same rationale as indexed_ui_core, so each widget's QTest binary
# under tests/ links this instead of duplicating the widget .cpp into every
# test executable.
add_library(indexed_ui_widgets STATIC
    ResultModel.h
    ResultModel.cpp
    SearchCoordinator.h
    SearchCoordinator.cpp
    ResultView.h
    ResultView.cpp
    SearchLineEdit.h
    SearchLineEdit.cpp
    FirstRunDialog.h
    FirstRunDialog.cpp
    SettingsDialog.h
    SettingsDialog.cpp
    IndexFileWatcher.h
    IndexFileWatcher.cpp
    PathList.h
    PathList.cpp
    PathText.h
    PathText.cpp
    UiStallDetector.h
    UiStallDetector.cpp
    AppIdentity.h
    AppIdentity.cpp
    MainWindow.h
    MainWindow.cpp
)

target_include_directories(indexed_ui_widgets
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(indexed_ui_widgets
    PUBLIC
        indexed_core
        indexed_ui_core
        Qt6::Widgets
        Qt6::DBus
)

indexed_enable_warnings(indexed_ui_widgets)

# The app icon, built in so the window has it even where no .desktop file is
# installed (src/ui/AppIdentity.h). The same PNGs packaging installs.
qt_add_resources(indexed_ui_widgets "app_icons"
    PREFIX "/icons"
    BASE "${CMAKE_SOURCE_DIR}/packaging/icons/hicolor"
    FILES
        "${CMAKE_SOURCE_DIR}/packaging/icons/hicolor/16x16/apps/indexed.png"
        "${CMAKE_SOURCE_DIR}/packaging/icons/hicolor/32x32/apps/indexed.png"
        "${CMAKE_SOURCE_DIR}/packaging/icons/hicolor/48x48/apps/indexed.png"
        "${CMAKE_SOURCE_DIR}/packaging/icons/hicolor/64x64/apps/indexed.png"
        "${CMAKE_SOURCE_DIR}/packaging/icons/hicolor/128x128/apps/indexed.png"
        "${CMAKE_SOURCE_DIR}/packaging/icons/hicolor/256x256/apps/indexed.png"
        "${CMAKE_SOURCE_DIR}/packaging/icons/hicolor/512x512/apps/indexed.png"
)

add_executable(indexed
    main.cpp
)

target_link_libraries(indexed
    PRIVATE
        indexed_core
        indexed_ui_core
        indexed_ui_widgets
        Qt6::Widgets
        Qt6::DBus
)

indexed_enable_warnings(indexed)

install(TARGETS indexed DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT gui)
install(FILES ${CMAKE_SOURCE_DIR}/packaging/indexed.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications COMPONENT gui)
install(FILES ${CMAKE_SOURCE_DIR}/packaging/metainfo/org.indexed.indexed.metainfo.xml
        DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo COMPONENT gui)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/packaging/icons/hicolor
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons COMPONENT gui)
