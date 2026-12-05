add_subdirectory(openETPServer)

if ( BUILD_OSDU_STUB_SERVER )
    add_subdirectory(osduStubServer)
endif()

if ( BUILD_ETPCPPGEN )
    add_subdirectory(etpcppgen)
endif()
