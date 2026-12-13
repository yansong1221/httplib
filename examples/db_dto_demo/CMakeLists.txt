set(MODULE db_dto_demo)

file(GLOB_RECURSE MODULE_SOURCES *.h *.cpp *.hpp *.cxx)
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${MODULE_SOURCES})

add_executable(${MODULE} ${MODULE_SOURCES})

target_link_libraries(${MODULE}
PRIVATE httplib
)

# 与库使用同一组能力特征位。
target_compile_definitions(${MODULE} PRIVATE ${HTTPLIB_FEATURE_DEFINITIONS})

if (MSVC)
    target_compile_options(${MODULE} PRIVATE /bigobj)
endif()

if(HTTPLIB_ENABLED_PCH)
    target_precompile_headers(${MODULE} PRIVATE ${HTTPLIB_PCH_HEADERS})
endif()
