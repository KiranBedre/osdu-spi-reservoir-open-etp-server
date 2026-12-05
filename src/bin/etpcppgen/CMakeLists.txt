project(etpcppgen)

# 3rd parties:
    USE_AVROCPP()
    USE_BOOST()
    USE_FMT()

add_executable(${PROJECT_NAME}
    etpcppgen.cpp
)

target_link_libraries(${PROJECT_NAME}
    PRIVATE
        oes_utils
        oes_common

    # 3rd Parties:
    PRIVATE
        ${AVROCPP_LIBRARIES}
        ${BOOST_LIBRARIES}
        ${FMT_LIBRARIES}
)
