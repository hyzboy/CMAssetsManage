# AssetPackManager —— 资源包管理器（Qt6 Widgets GUI）。
#
# 它管的「包」是**已挂载的目录资源包**（仓库根下的 res / ShaderLibrary 那种），
# 不是 APK/IPA 打包。见 README.md 与 CMAssetsManage/doc/Pack.md。
#
# 依赖方向：GUI → AssetToolsCommon（Qt-free 内核）。所有「什么算差异、该不该写、
# 挂载表怎么写」的判断都在内核里，界面只负责展示与线程调度。
# 这样 CLI 与 GUI 永远给出同样的结论，单测也不需要装 Qt。
#
# 找不到 Qt6 时优雅跳过，不影响引擎与 CLI 构建（与 GLTFConvertQt 同一策略）。

find_package(Qt6 6.5 COMPONENTS Core Gui Widgets QUIET)

if(NOT Qt6_FOUND)
    message(STATUS "AssetPackManager: Qt6 not found -> skipped (vcpkg install qtbase:x64-windows to enable)")
    return()
endif()

if(NOT TARGET AssetToolsCommon)
    message(STATUS "AssetPackManager: AssetToolsCommon unavailable -> skipped")
    return()
endif()

set(CMAKE_AUTOMOC ON)

add_executable(AssetPackManager WIN32
    src/main.cpp
    src/MainWindow.h
    src/MainWindow.cpp
)

target_include_directories(AssetPackManager PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(AssetPackManager PRIVATE
    QT_NO_KEYWORDS
    NOMINMAX
)

target_link_libraries(AssetPackManager
    PRIVATE
        AssetToolsCommon
        Qt6::Core Qt6::Gui Qt6::Widgets
)

set_target_properties(AssetPackManager PROPERTIES
    VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../../../.."
    FOLDER "CM/Tools"
)

if(MSVC)
    if(USE_STATIC_CRT)
        set_property(TARGET AssetPackManager PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    else()
        # 这里显式声明动态 CRT：vcpkg 的 Qt6 是 /MD 构建的。本机装的 Qt 同时带
        # /MDd 调试库，所以 Debug 配置也能直接链；若你的 Qt 只有 Release 库，
        # 这个目标请用 RelWithDebInfo/Release 构建（Qt 侧没有静态 CRT 版本）。
        set_property(TARGET AssetPackManager PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
    endif()
endif()

# vcpkg applocal 只拷 bin 下的 DLL，不拷 plugins —— 平台插件得自己部署，
# 否则 exe 起来就报 "could not find or load the Qt platform plugin windows"。
if(TARGET Qt6::QWindowsIntegrationPlugin)
    add_custom_command(TARGET AssetPackManager POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:AssetPackManager>/platforms"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:Qt6::QWindowsIntegrationPlugin>"
                "$<TARGET_FILE_DIR:AssetPackManager>/platforms/"
        COMMENT "Deploy Qt platform plugin (qwindows) for AssetPackManager"
    )
endif()
