# AssetPackManager —— 资源包管理器（Qt GUI）

## 先说清楚「资源包」是什么

这里的**包（pack）= 挂载表 `asset_mount.toml` 里的一个目录包**，例如 `E:/ULRE/res`、
`E:/ULRE/ShaderLibrary`。它是一堆已按逻辑路径组织的资产文件，靠 `AssetSourceFilesystem`
挂到引擎的 `AssetURI` 上被访问。

**它跟 APK / IPA / zip 打包没有任何关系。** 本工具不生成、不解开、也不碰任何归档文件；
它只会写两类文本：

| 会写 | 不会写 |
|------|--------|
| `<包根>/.asset_manifest.toml`（包清单：id / type / path / file / size / mtime / hash） | 任何 `.zip` `.tar` `.apk` 归档 |
| `<工作区>/asset_mount.toml`（挂载表，保留原注释与顺序） | 任何资产源文件的内容（仅 `打包` 按钮会注入 `AssetID` 注释行） |

需要出 APK 是 Android 工程侧的事（Gradle），资源包先按本工具更新干净，再由构建脚本把
目录塞进 `assets/`。两边的交接点就是这份 `.asset_manifest.toml`。

## 目录结构

```
src/Tools/
├─ AssetToolsCommon/        # Qt-free 内核：库 + 模型，CLI/GUI/单测共用
│  ├─ ManifestOps.*          #   扫描、比对、哈希、写清单（UpdatePack）
│  ├─ MountTable.*           #   asset_mount.toml 的保注释读写
│  └─ PackManagerModel.*     #   包列表 / 状态 / 未打包目录发现 / 目录与文件清单（ListDirectory）
├─ AssetManifestTool/        # 命令行外壳（薄，只剩参数与日志）
└─ AssetPackManager/         # 本 Qt GUI
   └─ src/{main,MainWindow}.{h,cpp}
```

依赖方向是单向的：`GUI → AssetToolsCommon → CMAssetsManage`。界面里没有任何业务判断，
所以 **CLI 与 GUI 对同一个包永远给出同样的结论**，回归测试也不需要装 Qt
（`test/TestPackManagerModel.cpp` 直接测内核）。

## 构建

```powershell
cmake -S E:/ULRE -B E:/ULRE/build          # 首次配置
cmake --build E:/ULRE/build --config Debug --target AssetPackManager
```

开关：

| 选项 | 默认 | 说明 |
|------|------|------|
| `CMASSETS_BUILD_TOOLS` | `ON` | 构建 `AssetToolsCommon` 与 `AssetManifestTool` |
| `CMASSETS_BUILD_GUI` | `ON` | 构建 Qt GUI；找不到 Qt6 或 `AssetToolsCommon` 时静默跳过 |

Qt 由 vcpkg 提供（与工程里 CMQT 模块同一路线）：

```powershell
vcpkg install qt6-base:x64-windows      # 工程根 CMakeLists 的说明口径
cmake -S E:/ULRE -B E:/ULRE/build -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake
```

POST_BUILD 会把 `platforms/qwindows.dll` 拷到 exe 旁边（vcpkg 的 applocal 只拷
`bin/`，不拷 plugins，少了这一步 exe 会报 "could not find or load the Qt platform
plugin windows"）。Debug 与 RelWithDebInfo 两个配置都已实测可链接、可启动。

## 运行

```powershell
AssetPackManager.exe [工作区根目录]
```

不带参数时依次尝试：当前目录向上找 8 层 `asset_mount.toml` → exe 所在目录向上找。
找到就把那个目录当工作区；都找不到就报错退出（不会瞎猜一个空工作区让人以为包没了）。

## 界面布局

整体是 p4view 那种三栏：目录树在左、文件列表在右、日志在最下面，没有主表。

界面固定用 **Fusion** 风格（`main.cpp` 里 `ApplyFusionStyle()`）：三栏密集表格 + 行前景色
在 windowsvista / windows11 这类原生风格下会被主题改写，跨平台也不同长相，Fusion 是自绘的，
颜色和度量都忠实于代码。设了环境变量 `QT_STYLE_OVERRIDE` 时尊重你的选择、不覆盖；
启动时日志栏会打出实际生效的风格名。

```
┌─ 资源包 [ res ▼ ] ┬─ 过滤 [……] ☐递归 ☐仅看差异 ─┐
│  目录树           │  文件列表                     │
├───────────────────┴───────────────────────────────┤
│ 日志（工具输出 + 每一条差异）              [清空] │
└───────────────────────────────────────────────────┘
```

- **左上「资源包」下拉**：当前工程 `asset_mount.toml` 里挂载的资源目录，切一下就是换浏览根。
  最后一项固定是「未打包目录」，显示 `扫描未打包目录` 的结果（没被任何挂载项收录的目录）。
- **左下目录树**：一个挂载项一个根节点（`res` / `ShaderLibrary` …），包内目录懒加载展开。
  列为 `目录 / 文件 / 资产 / 状态`，`状态` 是徽标（如 `! 17` 表示 17 个待更新或未收录）。
  徽标只统计本级加一级子目录（内核 `ListDirectory` 要 `sub_depth >= 2` 才返回目录数），
  所以父级数字不等于整棵子树的总和。右键未打包目录可以 `登记为资源包…`。
- **右侧文件列表**：树里选中目录的内容。列为
  `名称 / 逻辑路径 / 类型 / AssetID / 大小 / 修改时间 / 状态 / 清单哈希`。
  「缺失」行是清单里记着、盘上已经没有了的，从清单反查得到——只在文件列表出现，目录树徽标不计它。
  勾 `递归` 列出全部后代文件；勾 `仅看差异` 隐藏「已收录」与「非资产」行；
  `过滤` 框按 文件名 / 逻辑路径 / AssetID 做子串匹配。
- **底部日志**：工具输出 + **每一条差异**都单独成行，方便复制与回溯；浏览时的统计行
  （`浏览 /：3 项 已收录 0 待更新 0 未收录 0 缺失 0 非资产 3`）也写在这里。
- **行颜色**与内核 `PackFileMark` 一一对应：

  | 颜色 | 状态 | 含义 |
  |------|------|------|
  | 绿 | 已收录 | 清单里有，大小与修改时间都没变 |
  | 蓝 | 待更新 | 清单里有，但内容变了（大小或时间不同） |
  | 橙 | 未收录 | 看着像资产，清单里没有 |
  | 红 | 缺失 | 清单里记着，盘上没了 |
  | 灰 | 非资产 | `txt` / `hlsl` / 清单本身等不入库的文件 |

## 按钮语义

主工具栏按「风险从低到高」排：

| 按钮 | 做什么 | 写盘 |
|------|--------|------|
| 打开工作区 | 换根目录并刷新（要求目录含 `asset_mount.toml`） | 否 |
| 刷新 | 重读挂载表 + 重新 stat 各包 | 否 |
| 检查 | 只报差异，等价 `AssetManifestTool <dir> --check-only` | **否** |
| 更新 | 把差异写回该包 `.asset_manifest.toml` | 清单 |
| 打包 | 更新之外再把 `AssetID` 注入源文件 | 源文件 + 清单 |
| 一键更新全部 | 对所有可写包跑「更新」，只读与缺目录的包跳过并记原因 | 清单 |
| 扫描未打包目录 | 找出没被任何包收录的目录，结果显示在「未打包目录」这一项里 | 否 |

第二行「选项」工具条：`哈希算法`（默认 `XXH3-128`；清单里记录的算法与当前选择不同会提示
「算法已变更」）、「忽略 only_read」（勾上后仍跳过 `locked` 条目）、「注入 AssetID」
（等价于点「打包」）。

左栏的 `新增 / 编辑 / 移除 / 保存挂载表` 只维护挂载条目：前三个只改内存，`保存挂载表` 才落盘。
未改动时该按钮禁用，有改动时变为可用并标 `*`。

要点：

- **浏览是同步的**（读目录 + 读清单，点一下就出结果）；`检查 / 更新 / 打包 / 一键更新全部 /
  扫描未打包目录` 走子线程 `PackWorker`，期间弹模态进度框挡住界面——内核模型不加锁，挡住即无并发。
- 进度框的「中止」只停**下一个**包：当前包的写盘必须跑完，否则清单会留下半张。「检查」不写盘，所以没给取消按钮。
- **`only_read = true` 的包默认不写**。「一键更新全部」跳过它并在日志里说明原因；确实要改就在
  `编辑` 里取消只读再保存挂载表，或临时勾「忽略 only_read」。新登记的包默认 `only_read = false`，
  因为登记它的意图就是要维护它。
- 关窗口时若挂载表还是脏的、或后台任务还在跑，都会先确认，不会静默丢改动。
- 挂载名是条目主键，`编辑` 里不可改；要改名就删了重建（会丢 `AssetID` 关联，慎用）。
- `asset_mount.toml` 采用「保注释改写」：只重写目标块内的键值，块外注释、空行、顺序原样保留。
  结构复杂到无法安全改写的块会被拒绝并说明原因，而不是整表重排。写盘先写临时文件再改名，
  改名失败时把新内容留在临时文件并报路径，绝不覆盖成空。

## 与引擎侧的关系

- 清单里 `id` 是 **UUIDv7**，不是从路径或内容派生的。所以扫描时必须读旧清单
  （`load_manifest = true`），否则每次扫描都会给同一批资产发新 id，跨资产引用全断。
- 挂载表的 `only_read` 由 `ULRE/src/SceneGraph/asset/AssetSourceMount.cpp` 解析并转给
  `CreateSourceByFilesystem`；本工具写的字段与引擎读的是同一份约定。
- 差异行（`新增 / 已删 / 内容变化 / 元信息变化 / 改名 / 哈希失败`）由内核
  `PackDiffSummary::FormatOneLine()` 统一生成，CLI 日志、GUI 状态条与详情提示共用一份措辞。

## 另见

- 资源包概念与挂载表字段：`../../doc/Pack.md`
- 工具内核（`UpdatePack` / `MountTable` / `PackManagerModel`）：`../AssetToolsCommon/README.md`
- 内核回归测试：`../../../test/TestPackManagerModel.cpp`（`ctest -R TestPackManagerModel`）
