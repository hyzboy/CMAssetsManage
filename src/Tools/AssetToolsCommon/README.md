# AssetToolsCommon —— 资源包工具内核

CLI（`AssetManifestTool`）和 GUI（`AssetPackManager`）共用的逻辑层。
**不依赖 Qt，也不依赖任何 UI 库**，可被 ctest 直接调（见 `test/TestPackManagerModel.cpp`）。
这样做的唯一目的：命令行和图形界面永远算出一样的结果，不会各写一套判定逻辑而产生分歧。

```
AssetManifestTool (CLI)  ─┐
                          ├─→ AssetToolsCommon ─→ CMAssetsManage
AssetPackManager (Qt GUI) ┘        （本库）
```

## 三个头文件

| 文件 | 作用 |
|---|---|
| `MountTable.h/.cpp` | `asset_mount.toml` 的读写、挂载项编辑、脏标记 |
| `ManifestOps.h/.cpp` | 单个资源包的扫描 → 比对 → 清单生成（`UpdatePack`） |
| `PackManagerModel.h/.cpp` | 面向 UI 的会话层：包列表、目录树、未打包识别、一键更新 |

## ManifestOps：一条流水线

```
LoadPackManifest(dir)      读已有清单（读不到即视为无清单，不当错误）
ScanPackDirectory(dir)     遍历目录，算 hash，产出 AssetManifest
DiffPackTables(old, new)   配对同名逻辑路径 → added / deleted / modified / renamed / removed
WritePackManifest(...)     写 .asset_manifest.toml
        ↑
UpdatePack(dir, options, observer) 把上面串起来，返回 UpdateResult
```

- `UpdatePackOptions`：`hash_content`、`load_manifest`、`inject_source_id`、`only` 前缀过滤、
  `algorithm`（留空则用 `AssetManifest` 的默认算法，当前是 **XXH3-128**）。
- `IDiffObserver`：每条差异回调一次，CLI 用它打印明细；GUI 的进度显示也走同一接口。
- `PackDiffSummary`：五类计数 + `FormatOneLine()`（中文一行摘要，日志和状态栏都用它）。
- `DiffPackTables` **先算 hash 再填 added**，否则改名永远配对不上——这个顺序是修正过的，别动。

⚠️ `ScanPackDirectory` 必须 `load_manifest = true`：`AssetID` 是 **UUIDv7**，与路径和内容都无关。
每次全新扫描都会重铸全部 id，引用关系当场失效。这条是被测试逼出来的。

## MountTable：把用户的挂载表当文档对待

`asset_mount.toml` 是手写+工具混用的文件，所以这里刻意做了几件事：

- **注释保留**：未知键和 `#` 注释原样留在磁盘上（`RewriteBlock` 只替换认识的键值行）。
  曾有缺陷是丢掉行内注释，测试 `TestPackManagerModel` 已覆盖。
- **未知键保留**：引擎将来加新字段不会因为工具重写而丢数据。
- **脏标记**：只有真正改过才提示保存，启动后直接关闭不会无谓地标脏。
- **大小写保留**：根路径按磁盘实际大小写写回。
- **保存不丢数据**：先 `FileRename(新, 旧)` 再写新文件（注意参数顺序是 `FileRename(newname, oldname)`）。
  写完失败时旧文件仍在原位，绝不会出现"旧文件删了、新文件没写成"。

认识的键：`name`、`root`、`build_index`、`load_manifest`、`save_manifest`、`only_read`。
（`only_read` 是修正过的又一个点：引擎侧 `AssetSourceMount.cpp` 曾完全不解析它，只读声明形同废纸。）

## PackManagerModel：GUI 会话层

把"资源包管理器需要知道的事"做成可测试的纯数据操作，UI 只显示结果：
`RebuildFromMounts` / `AddPack` / `RemovePack` / `CheckPack` / `ApplyPack` / `ApplyAll` /
`ScanLevel`（逐层下钻，识别未打包目录）/ `StatPackDirectory` / `ResolveDir` / `ScanDirectory` /
`ListDirectory` / `InvalidateManifestCache` / `SortKey`。

### ListDirectory：给目录树和文件列表供数

```cpp
enum PackFileMark { PFM_NotAsset, PFM_Listed, PFM_Changed, PFM_Unlisted, PFM_Missing };

bool ListDirectory(const OSString &pack_root, const OSString &dir,
                   ManagedArray<PackDirItem>  &out_dirs,
                   ManagedArray<PackFileItem> &out_files,
                   int sub_depth = 2, bool recursive = false,
                   AnsiString *out_error = nullptr, const bool *stop = nullptr) const;
```

- `pack_root` / `dir` 是跨平台路径串（`OSString`）；`dir` 传空即包根。相对包根的
  `PackDirItem::rel` / `PackFileItem::rel` 里用 `/` 分隔，可直接和清单的逻辑路径比。
- 返回行的顺序固定：**子目录 → 本级（或递归后代）文件 → 缺失项**。缺失项是从清单反查
  盘上已不存在的逻辑路径，接在最后，`mark == PFM_Missing`。
- `sub_depth` 决定每个子目录额外下钻几层来填 `PackDirItem::stat.dirs`。GUI 传 `2`，
  所以树徽标只统计"本级 + 一级子目录"，不等于整棵子树的总和——要父级汇总得自己累加。
- `recursive = true` 时 `out_files` 含全部后代；`stop` 指向的标志一旦被置位就立刻返回
  **已拿到的部分**并返回 `true`，GUI 切目录时用它中断上一次枚举。
- 判定颜色/状态用 `PackFileItem::mark`；`PackDirItem::stat` 里的 `listed / changed /
  unlisted / missing` 是同一套分类在目录粒度上的计数。
- 清单带缓存。`Refresh()` 第一件事就是 `InvalidateManifestCache()`，`ApplyPack` /
  `AddPack` / `UpdateMount` / `RemoveMount` 同样会清，所以"更新完再浏览"永远不会读到旧清单。
- `AssetManifestInfo::updated_at` 是 unix 秒，目录枚举给的 `mtime` 是 1601 起的
  100ns tick，**两者不能直接比大小**。

⚠️ 这里用的是 `PackManagerModel`，不是 `QAbstractItemModel` —— 工具内核不能出现 Qt 类型。
`MainWindow` 只把这里的结构体搬进树和列表。
目录树只列"像资源类型"的后缀（`LooksAssetExt`），因为 `AssetIndex::DeriveLogical`
只承认以已知资源后缀结尾的文件。

## 已知环境坑（写在这里免得下次重踩）

- `AnsiString` **没有 `char8_t` 重载**：`GLogXxx(u8"中文")` 能编译，但
  `u8"a" + AnsiString::numberOf(...)` 报 C2677/C2679。拼字符串请用普通窄字面量——
  全工程开了 `/utf-8`（CMCMakeModule/compiler.cmake），普通窄字面量本身就是 UTF-8。
- `hgl::filesystem::GetExtension` / `RemoveExtension` / `GetStem`（CMCore）是坏的：
  它们给"从尾部跳过 N 个字符"语义的 `FindRightChar(off, ch)` 传了 `end-1`，
  于是几乎任何文件名都返回空。本库用 `PackManagerModel.cpp` 内的 `SuffixOfName()` 绕开，
  **不要去改 CMCore**（独立子模块，需单独提 issue）。
