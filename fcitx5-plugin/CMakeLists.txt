cmake_minimum_required(VERSION 3.16)
project(sunshineinput CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
include(GNUInstallDirs)

find_package(Fcitx5Core REQUIRED)

# ---------- 注入扩展（fcitx5 addon，so） ----------
# 安装到 $libdir/fcitx5/（与本机 fcitx5 5.1.19 的 addon 目录布局一致）
add_library(sunshineinput MODULE src/sunshineinput.cpp)
set_target_properties(sunshineinput PROPERTIES PREFIX "lib")
target_link_libraries(sunshineinput Fcitx5::Core)
# 源码直接用 <fcitx-utils/...> 并调用 fcitx::now()，显式链上 Utils，
# 避免 MODULE 在 dlopen 时因符号解析失败而加载不起来。
if(TARGET Fcitx5::Utils)
  target_link_libraries(sunshineinput Fcitx5::Utils)
endif()
target_compile_options(sunshineinput PRIVATE -Wall -Wextra)

install(TARGETS sunshineinput
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/fcitx5)
install(FILES sunshineinput.conf DESTINATION ${CMAKE_INSTALL_DATADIR}/fcitx5/addon)
