cmake_minimum_required(VERSION 3.10)
project(rknn_yolo_project LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
include(CTest)
find_package(Threads REQUIRED)

# There is deliberately no system OpenCV fallback. The aarch64 SDK and runtime
# closure must be bundled with this project under third_party.
set(THIRD_PARTY_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party" CACHE PATH "Bundled dependency root")
set(RKNN_API_ROOT "${THIRD_PARTY_ROOT}/rknn/runtime/Linux/librknn_api" CACHE PATH "Bundled RKNN runtime root")
set(OPENCV_ROOT "${THIRD_PARTY_ROOT}/opencv" CACHE PATH "Bundled OpenCV SDK root")
set(BUNDLED_RUNTIME_DIR "${THIRD_PARTY_ROOT}/runtime/aarch64" CACHE PATH "Bundled transitive runtime root")

set(RKNN_INCLUDE_DIR "${RKNN_API_ROOT}/include")
set(RKNN_LIB_DIR "${RKNN_API_ROOT}/aarch64")
set(RKNN_RT_LIB "${RKNN_LIB_DIR}/librknnrt.so")
set(OPENCV_INCLUDE_DIR "${OPENCV_ROOT}/include/opencv4")
set(OPENCV_LIB_DIR "${OPENCV_ROOT}/lib/aarch64")

function(require_file path description)
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR
            "Missing ${description}: ${path}\n"
            "All RKNN/OpenCV dependencies must be bundled under third_party.\n"
            "On the RK3588 development board, run scripts/vendor_opencv_from_rk3588.sh "
            "to import the matching OpenCV SDK.")
    endif()
endfunction()

function(import_shared_library target path)
    require_file("${path}" "shared library for ${target}")
    add_library(${target} SHARED IMPORTED GLOBAL)
    set_target_properties(${target} PROPERTIES IMPORTED_LOCATION "${path}")
endfunction()

require_file("${RKNN_INCLUDE_DIR}/rknn_api.h" "RKNN header")
require_file("${RKNN_RT_LIB}" "RKNN runtime")
require_file("${OPENCV_INCLUDE_DIR}/opencv2/core.hpp" "OpenCV header")

import_shared_library(rknn::runtime "${RKNN_RT_LIB}")
foreach(opencv_module core imgproc imgcodecs dnn videoio highgui)
    import_shared_library(opencv::${opencv_module}
        "${OPENCV_LIB_DIR}/libopencv_${opencv_module}.so")
endforeach()

add_executable(rknn_yolo_detector
    src/yolo_main.cpp
    src/rknn_yolo_detector.cpp
    src/rknn_yolo_infer.cpp
    src/rknn_support_utils.cpp
    src/opencv_frame_source.cpp
    src/com_proto.c
    src/json_lite.c
)

target_include_directories(rknn_yolo_detector PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${RKNN_INCLUDE_DIR}"
    "${OPENCV_INCLUDE_DIR}"
)
target_link_libraries(rknn_yolo_detector PRIVATE
    opencv::highgui
    opencv::videoio
    opencv::dnn
    opencv::imgcodecs
    opencv::imgproc
    opencv::core
    rknn::runtime
    Threads::Threads
    dl
)

# DT_RPATH is intentional: it is inherited by transitive bundled libraries,
# including video and GUI backends. No LD_LIBRARY_PATH is required at runtime.
#
# 用 CMake list 表达三个搜索目录，再拼成 ':' 分隔串。
# 直接写成一整串带冒号的字符串容易被后续拼接带出空项（空项 = 当前目录，
# 可被同名 .so 劫持），见 cmake/check_rpath.cmake 的校验。
# 这里用 string(REPLACE) 而不是 list(JOIN)，保持 cmake_minimum_required(3.10) 可用。
set(BUNDLED_RPATH_DIRS
    "$ORIGIN/../third_party/opencv/lib/aarch64"
    "$ORIGIN/../third_party/rknn/runtime/Linux/librknn_api/aarch64"
    "$ORIGIN/../third_party/runtime/aarch64")
string(REPLACE ";" ":" BUNDLED_RPATH "${BUNDLED_RPATH_DIRS}")

# 构建后校验 RPATH 里没有空项。目前只告警：空项来源需要在板上用 readelf
# 确认一次；确认干净后可把 check_rpath.cmake 里的 WARNING 改成 FATAL_ERROR。
find_program(READELF_EXECUTABLE readelf)
function(attach_rpath_check target)
    if(READELF_EXECUTABLE)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND}
                    "-DREADELF=${READELF_EXECUTABLE}"
                    "-DBINARY=$<TARGET_FILE:${target}>"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_rpath.cmake"
            VERBATIM)
    endif()
endfunction()
# BUILD_WITH_INSTALL_RPATH：构建树也只用 INSTALL_RPATH。否则 CMake 会自动把链接时
# 用到的库目录（/home/<user>/.../third_party/... 这类绝对路径）追加进来，而这个目标
# 的链接项里含有裸名库，拼接后在末尾留下一个空项（语义 = 当前目录，可被同名 .so
# 劫持）。板上实测对比：capture_images 无空项，本目标多出一个 ':'，多出来的正是
# 自动追加段。$ORIGIN/../third_party 在 build/ 与 bin/ 两个位置都成立。
set_target_properties(rknn_yolo_detector PROPERTIES
    BUILD_RPATH "${BUNDLED_RPATH}"
    INSTALL_RPATH "${BUNDLED_RPATH}"
    BUILD_WITH_INSTALL_RPATH TRUE
)
attach_rpath_check(rknn_yolo_detector)
# --disable-new-dtags makes the bundled paths become DT_RPATH, which matters at
# RUNTIME. It does nothing for the link step: DT_RPATH is not consulted when ld
# resolves the indirect dependencies of libopencv_*.so (libprotobuf.so.17,
# libdc1394.so.22, libIlmImf-2_3.so.24, libgdal.so.26). Those live only in the
# bundled runtime closure, so ld needs an explicit -rpath-link.
target_link_options(rknn_yolo_detector PRIVATE
    "-Wl,--disable-new-dtags"
    "-Wl,-rpath-link,${BUNDLED_RUNTIME_DIR}"
)

if(BUILD_TESTING)
    add_executable(rknn_yolo_support_tests
        tests/rknn_yolo_support_tests.cpp
        src/rknn_support_utils.cpp
    )
    target_include_directories(rknn_yolo_support_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${RKNN_INCLUDE_DIR}"
        "${OPENCV_INCLUDE_DIR}"
    )
    add_test(NAME rknn_yolo_support_tests COMMAND rknn_yolo_support_tests)

    set(INVALID_CONFIG_DIR "${CMAKE_CURRENT_BINARY_DIR}/tests/invalid_core_sequence")
    file(MAKE_DIRECTORY "${INVALID_CONFIG_DIR}")
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/detector_config_invalid_sequence.txt"
        "${INVALID_CONFIG_DIR}/detector_config.txt"
        COPYONLY
    )
    add_test(NAME rknn_yolo_rejects_invalid_core_sequence COMMAND rknn_yolo_detector)
    # 只断言「非零退出码」，不要再叠加 PASS_REGULAR_EXPRESSION：
    # CMake 一旦设置它，退出码就不再参与判定、只认输出匹配；
    # 与 WILL_FAIL 组合时，正则匹配成功反而被判为失败。
    # 错误文案仍进 ctest 日志，需要核对内容时看日志即可。
    set_tests_properties(rknn_yolo_rejects_invalid_core_sequence PROPERTIES
        WORKING_DIRECTORY "${INVALID_CONFIG_DIR}"
        WILL_FAIL TRUE
    )
endif()

install(TARGETS rknn_yolo_detector RUNTIME DESTINATION bin)
install(DIRECTORY models third_party DESTINATION .)
install(DIRECTORY conversion DESTINATION . FILES_MATCHING PATTERN "*.py" PATTERN "*.md")
install(FILES detector_config.txt README.md PT_TO_RKNN_GUIDE.md run_demo.txt DESTINATION .)
install(PROGRAMS scripts/run_yolo.sh DESTINATION scripts)

add_executable(capture_images src/capture_images.cpp)
target_include_directories(capture_images PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${RKNN_INCLUDE_DIR}"
    "${OPENCV_INCLUDE_DIR}"
)
target_link_libraries(capture_images PRIVATE
    opencv::highgui
    opencv::videoio
    opencv::imgcodecs
    opencv::imgproc
    opencv::core
    Threads::Threads
)
set_target_properties(capture_images PROPERTIES
    BUILD_RPATH "${BUNDLED_RPATH}"
    INSTALL_RPATH "${BUNDLED_RPATH}"
    BUILD_WITH_INSTALL_RPATH TRUE
)
attach_rpath_check(capture_images)
target_link_options(capture_images PRIVATE
    "-Wl,-rpath-link,${BUNDLED_RUNTIME_DIR}"
)
