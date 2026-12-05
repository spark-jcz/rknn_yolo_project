# RPATH 校验的 POST_BUILD 入口：只做转发，判定逻辑在 scripts/check_rpath.sh。
#
# 为什么不用纯 CMake 实现：CMake 正则对换行、字符类（[^]]）的处理各版本有别，
# 这段逻辑又只在构建时跑一次、错了很难察觉；写成 bash 可以直接喂假 readelf 单测。
#
# 用法：cmake -DREADELF=<readelf> -DBINARY=<可执行文件> -P cmake/check_rpath.cmake

if(NOT DEFINED READELF OR NOT DEFINED BINARY)
    message(FATAL_ERROR "check_rpath.cmake 需要 -DREADELF=<readelf 路径> -DBINARY=<可执行文件>")
endif()

execute_process(
    COMMAND bash "${CMAKE_CURRENT_LIST_DIR}/../scripts/check_rpath.sh" "${READELF}" "${BINARY}"
    RESULT_VARIABLE check_rc)

if(NOT check_rc EQUAL 0)
    message(FATAL_ERROR "[RPATH] 校验未通过（rc=${check_rc}），见上方输出")
endif()
