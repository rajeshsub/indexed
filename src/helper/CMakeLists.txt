add_executable(indexed-helper
    main_helper.cpp
)

target_link_libraries(indexed-helper
    PRIVATE
        indexed_core
)

indexed_enable_warnings(indexed-helper)

# The helper and its polkit policy are the "helper" install component, which
# the .rpm and .deb packages ship and the AppImage leaves out (docs/adr/0018).
configure_file(${CMAKE_SOURCE_DIR}/packaging/polkit/org.indexed.helper.policy.in
               ${CMAKE_CURRENT_BINARY_DIR}/org.indexed.helper.policy @ONLY)

install(TARGETS indexed-helper
        DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/indexed
        COMPONENT helper)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/org.indexed.helper.policy
        DESTINATION ${CMAKE_INSTALL_DATADIR}/polkit-1/actions
        COMPONENT helper)
