cmake_minimum_required(VERSION 3.16)
project(vblk C)

# 设置C标准
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# 编译选项
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra -pthread")
set(CMAKE_C_FLAGS_DEBUG "-g -O0 -DDEBUG")
set(CMAKE_C_FLAGS_RELEASE "-O2 -DNDEBUG")

# 如果没有指定构建类型，默认为Release
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Choose the type of build" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release")
endif()

# 包含目录
include_directories(src/common)
include_directories(src/server)
include_directories(src/client)

# 查找源文件
file(GLOB SERVER_SOURCES 
    "src/server/*.c"
    "src/common/*.c"
)

set(CLI_MULTI_SOURCES
    src/client/cli_multi.c
    src/common/util.c
)

set(CLI_PERSIST_SOURCES
    src/client/cli_persistent.c
    src/common/util.c
)

# 创建可执行文件
add_executable(vblk-server ${SERVER_SOURCES})
add_executable(vblk-cli-short ${CLI_MULTI_SOURCES})
add_executable(vblk-cli-persist ${CLI_PERSIST_SOURCES})

# 链接库
target_link_libraries(vblk-server pthread)
target_link_libraries(vblk-cli-short pthread)
target_link_libraries(vblk-cli-persist pthread)

# 设置输出目录
set_target_properties(vblk-server vblk-cli-short vblk-cli-persist
    PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)

# 安装规则
install(TARGETS vblk-server vblk-cli-short vblk-cli-persist
    RUNTIME DESTINATION bin
)

# 安装脚本
install(DIRECTORY scripts/
    DESTINATION bin/scripts
    FILES_MATCHING PATTERN "*.sh"
    PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                GROUP_READ GROUP_EXECUTE
                WORLD_READ WORLD_EXECUTE
)

# 安装文档
install(FILES README.md
    DESTINATION share/doc/vblk
)

# 添加自定义目标
add_custom_target(clean-artifacts
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/clean_artifacts.sh
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "Cleaning vblk artifacts"
)

# 添加测试目标
add_custom_target(test-multi
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_multi.sh
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    DEPENDS vblk-server vblk-cli-short
    COMMENT "Running multi-device test"
)

add_custom_target(test-reconnect
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_reconnect_recovery.sh
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    DEPENDS vblk-server vblk-cli-short
    COMMENT "Running reconnect recovery test"
)

add_custom_target(test-connection
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_connection_comparison.sh
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    DEPENDS vblk-server vblk-cli-short vblk-cli-persist
    COMMENT "Running connection mode comparison test"
)

# 添加全部测试目标
add_custom_target(test-all
    DEPENDS test-multi test-reconnect test-connection
    COMMENT "Running all tests"
)

# 显示构建信息
message(STATUS "")
message(STATUS "=== vblk 虚拟块设备系统构建配置 ===")
message(STATUS "构建类型: ${CMAKE_BUILD_TYPE}")
message(STATUS "C编译器: ${CMAKE_C_COMPILER}")
message(STATUS "C标准: ${CMAKE_C_STANDARD}")
message(STATUS "编译选项: ${CMAKE_C_FLAGS}")
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    message(STATUS "调试选项: ${CMAKE_C_FLAGS_DEBUG}")
else()
    message(STATUS "优化选项: ${CMAKE_C_FLAGS_RELEASE}")
endif()
message(STATUS "")
message(STATUS "构建目标:")
message(STATUS "  vblk-server       - 虚拟块设备服务器")
message(STATUS "  vblk-cli-short    - 短连接模式客户端")
message(STATUS "  vblk-cli-persist  - 长连接模式客户端")
message(STATUS "")
message(STATUS "测试目标:")
message(STATUS "  make test-multi      - 多设备测试")
message(STATUS "  make test-reconnect  - 重连恢复测试")
message(STATUS "  make test-connection - 连接模式对比测试")
message(STATUS "  make test-all        - 运行所有测试")
message(STATUS "")
message(STATUS "其他目标:")
message(STATUS "  make clean-artifacts - 清理临时文件")
message(STATUS "  make install         - 安装到系统")
message(STATUS "=======================================")
message(STATUS "")

# 启用测试框架（可选）
enable_testing()

# 添加CTest测试
add_test(NAME MultiDeviceTest
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_multi.sh
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)

add_test(NAME ReconnectRecoveryTest
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_reconnect_recovery.sh
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)

add_test(NAME ConnectionComparisonTest
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_connection_comparison.sh
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)

# 设置测试属性
set_tests_properties(MultiDeviceTest ReconnectRecoveryTest ConnectionComparisonTest
    PROPERTIES
    TIMEOUT 60
    LABELS "integration"
)

# 添加CPack支持（打包）
set(CPACK_PACKAGE_NAME "vblk")
set(CPACK_PACKAGE_VERSION "1.0.0")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "简易vblk虚拟块设备系统")
set(CPACK_PACKAGE_VENDOR "vblk项目")
set(CPACK_PACKAGE_CONTACT "vblk@example.com")
set(CPACK_PACKAGE_DESCRIPTION_FILE "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/README.md")

# 设置打包格式
if(WIN32)
    set(CPACK_GENERATOR "ZIP")
else()
    set(CPACK_GENERATOR "TGZ;DEB")
endif()

# DEB包特定设置
set(CPACK_DEBIAN_PACKAGE_DEPENDS "libc6")
set(CPACK_DEBIAN_PACKAGE_SECTION "utils")
set(CPACK_DEBIAN_PACKAGE_PRIORITY "optional")

include(CPack)
