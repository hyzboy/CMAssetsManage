# CMAssetsManage 自测台架。
#
# 这些用例只依赖 CMCore / CMMath + CMAssetsManage，不引用任何 ULRE 头文件。
# 之所以单独成台架而不复用 ULRE 的 add_ecs_test：后者链 ULRE::Engine，一旦用例
# 偷偷用上 hgl/graph、hgl/ecs，缺陷会被整个引擎链进来而掩盖掉。这里只链
# CMAssetsManage，边界破了就编译不过 —— 这正是本目录存在的意义。
#
# 三个用例都是纯数据用例（无窗口 / 无设备 / 无文件 IO），因此无显卡机器与 CI 也能跑。
function(add_assets_test target_name)
    add_executable(${target_name} ${ARGN})
    target_link_libraries(${target_name} PRIVATE CMAssetsManage)

    if(WIN32)
        target_link_libraries(${target_name} PRIVATE ${HGL_MATH_LIB})
    endif()

    set_target_properties(${target_name} PROPERTIES FOLDER "CM/Tests/CMAssetsManage")

    if(MSVC)
        set_target_properties(${target_name} PROPERTIES
            VS_DEBUGGER_WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    endif()
endfunction()

# 统一序列化框架：Value 树、Archive 双端遍历、TOML 往返、缺键语义、严格键校验。
add_assets_test(TestSerializeArchive TestSerializeArchive.cpp)

# 统一资产 URI 的解析/拼写契约（纯文本 -> 段，不涉及任何资产实现）。
add_assets_test(TestAssetURI TestAssetURI.cpp)

# 资产唯一身份标识：UUIDv7 生成、文本/字节往返、严格解析、ID 寻址定位段。
add_assets_test(TestAssetID TestAssetID.cpp)

# 资产索引表：逻辑路径推导、双主键一致性、覆盖语义、批量规模。
add_assets_test(TestAssetIndex TestAssetIndex.cpp)

# 清单持久化：TOML 往返、包级算法、缺失/损坏/版本过新的三种失败语义、稳定输出。
add_assets_test(TestAssetManifest TestAssetManifest.cpp)

# 双向依赖图：正反向一致、整体替换、传递闭包、拓扑序与环检测。
add_assets_test(TestAssetDependencyGraph TestAssetDependencyGraph.cpp)

# 包裹机制：pack 段拼写、路径规范化、目录包裹后端的真实读写与统一取流入口。
add_assets_test(TestAssetPack TestAssetPack.cpp)

# MetaObject: meta/payload 两层生命周期契约（原 CMCore examples/system/MetaObjectTest，
# 随 MetaObject 一起下沉到本库）。
add_assets_test(MetaObjectTest MetaObjectTest.cpp)

# 物理卷路由器：归一化、编号分配、重复登记原地更新、最长前缀匹配与路径分量边界。
add_assets_test(TestPhysicalVolumeRouter TestPhysicalVolumeRouter.cpp)

# 按设备分流调度器：生命周期、默认通道降级、成功/失败回调分发、统计合计。
# 唯一读文件+起线程的用例（只读本目录 CMakeLists.txt，不写文件）。
add_assets_test(TestAssetIODispatcher TestAssetIODispatcher.cpp)

# CPU 任务池：生命周期、WorkerAny 执行、失败传播、输入/输出侧亲和性、统计自洽，
# 以及分流 A（通用反序列化）与分流 B（元信息快切）两个具体任务。
add_assets_test(TestAssetCPUTaskPool TestAssetCPUTaskPool.cpp)

# 加载管理器：TaskReceiver 中继(纯 receiver/缓存命中/混合/handler 语义)、
# 自定义字节源、在途预算不占用管理器自身但走调度器、失败路径中继。
# 同样只读本目录 CMakeLists.txt，不写文件。
add_assets_test(TestLoadedFileManager TestLoadedFileManager.cpp)

# Android 资源包后端（位置透明 URI）：apk/ext/data 段、清单优先、现场扫描、
# 越界拒绝、provider 副本所有权、统一取流。靠注入目录容器在桌面平台跑同一套断言。
add_assets_test(TestAssetSourceAndroid TestAssetSourceAndroid.cpp)

# 资源包管理内核（GUI 与 CLI 共用的状态层，不依赖 Qt）：挂载表保注释往返、
# 目录归一化与保留名、未打包目录扫描、check-only 差异与改名配对。
# 工具库没启用时（CMASSETS_BUILD_TOOLS=OFF）这个用例一并跳过。
if(TARGET AssetToolsCommon)
    add_assets_test(TestPackManagerModel TestPackManagerModel.cpp)
    target_link_libraries(TestPackManagerModel PRIVATE AssetToolsCommon)
endif()

# BUILD_TESTING 由 ULRE 主仓根 CMakeLists 的 include(CTest) 定义；本库单独配置时
# 没有这个变量，此时同样注册（add_test 在未 enable_testing() 的目录里也无害）。
# 名称与 LABELS 沿用它们在 src/ecs/CMakeLists.txt 里登记时的值，按 label 过滤的脚本不受影响。
if(NOT DEFINED BUILD_TESTING OR BUILD_TESTING)
    add_test(NAME TestSerializeArchive COMMAND TestSerializeArchive
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(TestSerializeArchive PROPERTIES LABELS "serialize;archive")

    add_test(NAME TestAssetURI COMMAND TestAssetURI
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(TestAssetURI PROPERTIES LABELS "asset;uri")

    add_test(NAME TestAssetID COMMAND TestAssetID
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(TestAssetID PROPERTIES LABELS "asset;id")

    add_test(NAME TestAssetIndex COMMAND TestAssetIndex
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(TestAssetIndex PROPERTIES LABELS "asset;index")

    add_test(NAME TestAssetManifest COMMAND TestAssetManifest
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(TestAssetManifest PROPERTIES LABELS "asset;manifest")

    add_test(NAME TestAssetDependencyGraph COMMAND TestAssetDependencyGraph
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(TestAssetDependencyGraph PROPERTIES LABELS "asset;dependency")

    add_test(NAME TestAssetPack COMMAND TestAssetPack
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(TestAssetPack PROPERTIES LABELS "asset;pack")

    add_test(NAME MetaObjectTest COMMAND MetaObjectTest
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(MetaObjectTest PROPERTIES LABELS "object;asset")

    add_test(NAME TestPhysicalVolumeRouter COMMAND TestPhysicalVolumeRouter
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(TestPhysicalVolumeRouter PROPERTIES LABELS "asset;io")

    add_test(NAME TestAssetIODispatcher COMMAND TestAssetIODispatcher
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(TestAssetIODispatcher PROPERTIES LABELS "asset;io")

    add_test(NAME TestAssetCPUTaskPool COMMAND TestAssetCPUTaskPool
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(TestAssetCPUTaskPool PROPERTIES LABELS "asset;cpu")

    # 上面 add_assets_test 建了这个目标却漏了登记，ctest 一直跑不到它。
    add_test(NAME TestLoadedFileManager COMMAND TestLoadedFileManager
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(TestLoadedFileManager PROPERTIES LABELS "asset;load")

    add_test(NAME TestAssetSourceAndroid COMMAND TestAssetSourceAndroid
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(TestAssetSourceAndroid PROPERTIES LABELS "asset;android")

    if(TARGET AssetToolsCommon)
        add_test(NAME TestPackManagerModel COMMAND TestPackManagerModel
                 WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
        set_tests_properties(TestPackManagerModel PROPERTIES LABELS "asset;gui")
    endif()
endif()