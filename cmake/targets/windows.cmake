# windows specific target definitions
set_target_properties(sunshine PROPERTIES LINK_SEARCH_START_STATIC 1)
set(CMAKE_FIND_LIBRARY_SUFFIXES ".dll")
find_library(ZLIB ZLIB1)
target_sources(sunshine PRIVATE $<TARGET_OBJECTS:sunshine_rc_object>)
list(APPEND SUNSHINE_EXTERNAL_LIBRARIES Windowsapp.lib)

if(AURORA_SUNSHINE_HOST)
    set(aurora_session_display_sources
        "${CMAKE_SOURCE_DIR}/src/aurora_session_displays.cpp"
        "${CMAKE_SOURCE_DIR}/src/platform/windows/aurora_session_displays.cpp")
    target_sources(${sunshine_engine_target} PRIVATE ${aurora_session_display_sources})
    list(APPEND SUNSHINE_TARGET_FILES ${aurora_session_display_sources})
    # The managed runtime checks the interactive user's session and lock state.
    list(APPEND SUNSHINE_EXTERNAL_LIBRARIES Wtsapi32.lib version.lib shell32 ole32 uuid advapi32 powrprof)
else()
    list(APPEND SUNSHINE_EXTERNAL_LIBRARIES Wtsapi32.lib version.lib)
endif()
