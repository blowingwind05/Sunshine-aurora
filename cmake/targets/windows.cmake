# windows specific target definitions
set_target_properties(sunshine PROPERTIES LINK_SEARCH_START_STATIC 1)
set(CMAKE_FIND_LIBRARY_SUFFIXES ".dll")
find_library(ZLIB ZLIB1)
target_sources(sunshine PRIVATE $<TARGET_OBJECTS:sunshine_rc_object>)
list(APPEND SUNSHINE_EXTERNAL_LIBRARIES Windowsapp.lib)

if(AURORA_SUNSHINE_HOST)
    set(aurora_windows_sources
        "${CMAKE_SOURCE_DIR}/src/aurora_session_displays.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/aurora_service_wgc_worker.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/aurora_session_displays.cpp")
    target_sources(${sunshine_engine_target} PRIVATE ${aurora_windows_sources})
    list(APPEND SUNSHINE_TARGET_FILES ${aurora_windows_sources})
    # WGC launches with the interactive user's token and environment.
    list(APPEND SUNSHINE_EXTERNAL_LIBRARIES Wtsapi32.lib version.lib shell32 ole32 uuid advapi32 powrprof userenv)
else()
    list(APPEND SUNSHINE_EXTERNAL_LIBRARIES Wtsapi32.lib version.lib)
endif()
