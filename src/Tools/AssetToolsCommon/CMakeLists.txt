# AssetToolsCommon —— 资源包工具的 Qt-free 内核（静态库）。
#
# 里面放的是「离线工具共用的业务逻辑」，刻意不依赖 Qt，也不依赖窗口/事件循环：
#   · ManifestOps —— 扫描 / 建清单 / 双向对拍 / 改名识别 / 源文件注入 AssetID；
#   · MountTable  —— asset_mount.toml 的保注释读写；
#   · PackManagerModel —— 界面/CLI 共用的状态层（每个包什么情况、该怎么修）。
#
# 为什么单独成一个库：命令行 AssetManifestTool 与 Qt 界面 AssetPackManager 要做
# 的是同一件事。逻辑写两遍，早晚一遍对、一遍错 —— 而「工具说没问题、引擎说找不到」
# 是最难查的那类问题。所以两个前端都链接本库，各自只留参数解析与展示。
#
# 也因此本库必须能在**没有 Qt** 的环境里编译（引擎 Debug 配置、CI、单测），
# 所以这里不 find_package(Qt6)，测试可以直接链接它。
#
# 依赖形态与 AssetManifestTool 一致：CMAssetsManage 提供清单/索引/文件系统实现，
# CMHash 提供散列算法本体，CMCore 提供字符串/容器/IO 与 HashFile 封装。
IF(NOT TARGET CMHash)
    MESSAGE(STATUS "AssetToolsCommon: CMHash is not in this build, skipping the tools kernel")
    RETURN()
ENDIF()

add_library(AssetToolsCommon STATIC
    ManifestOps.cpp
    MountTable.cpp
    PackManagerModel.cpp
)

target_include_directories(AssetToolsCommon PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(AssetToolsCommon PUBLIC CMAssetsManage)
target_link_libraries(AssetToolsCommon PUBLIC CMHash)
target_link_libraries(AssetToolsCommon PUBLIC CMCore)

IF(WIN32)
    # add_cm_library 只 PRIVATE 链接 ${HGL_MATH_LIB}，静态库消费者需自行认领。
    target_link_libraries(AssetToolsCommon PUBLIC ${HGL_MATH_LIB})
ENDIF()

set_target_properties(AssetToolsCommon PROPERTIES FOLDER "CM/Tools")
