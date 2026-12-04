#pragma once

// ManifestOps —— 「一个目录 = 一个资源包」的离线内核。
//
// 这里放的是**与 UI 无关、与进程入口无关**的那部分逻辑：读清单、扫目录、
// 对拍差异、算内容哈希、写回清单、给源文件注入首行 ID。
//
// 为什么要把它们从 AssetManifestTool/main.cpp 里抽出来：
//   · 命令行工具和 Qt 资源包管理器必须给出**完全一致**的差异结论。两处各写
//     一遍「什么算新增、什么算变了」，迟早出现「GUI 说干净、CI 说不一致」；
//   · 这块逻辑可脱离 Qt 单测（test/TestPackManagerModel.cpp 直接调它）。
//
// 术语约定（与 doc/Pack.md 一致）：
//   「资源包」= 一个被挂载的目录（如 E:/ULRE/res），不是 APK/AAB 打包产物。
//   本内核只处理资源包的**清单**，不产出任何可安装包。
//
// 依赖边界：只依赖 CMAssetsManage / CMCore / CMHash，不含任何 GUI 代码。

#include <hgl/asset/AssetID.h>
#include <hgl/asset/AssetIndex.h>
#include <hgl/asset/AssetManifest.h>
#include <hgl/filesystem/Path.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/util/hash/Hash.h>

namespace hgl
{
    namespace asset
    {
        namespace tools
        {
            /// 逐项差异的回调。内核不假设「差异往哪去」：CLI 打日志、GUI 填表格、
            /// 测试数计数，各自实现，内核不持有任何输出设备。
            class IDiffObserver
            {
            public:

                virtual ~IDiffObserver() = default;

                /**
                 * @param kind   人读的分类名（UTF-8：新增/已删/已改/改名/哈希失败）
                 * @param entry  对应条目（改名时给的是**新**条目）
                 */
                virtual void OnDiffItem(const char *kind, const AssetIndexEntry &entry) = 0;

            };//class IDiffObserver

            /// 一次对拍的计数结果。GUI 徽标和 CLI 退出码共用同一份判定。
            struct PackDiffSummary
            {
                int added        = 0;   ///<清单里没有、磁盘上有
                int removed      = 0;   ///<清单里有、磁盘上没有
                int hash_changed = 0;   ///<内容变了
                int meta_changed = 0;   ///<size 或 mtime 变了（内容未必变）
                int renamed      = 0;   ///<由「新增」与「已删」按内容哈希配对出来的重命名
                int hash_failed  = 0;   ///<读不到 / 算不出
                int listed       = 0;   ///<已回调给观察者的条数（供上层自行截断）

                bool algo_changed = false;  ///<包级算法与清单记录的不一致

                bool HasDifference() const
                {
                    return added != 0 || removed != 0 || hash_changed != 0 ||
                           meta_changed != 0 || renamed != 0 || algo_changed;
                }

                /// 干净 = 无差异且所有哈希都算出来了
                bool IsClean() const { return !HasDifference() && hash_failed == 0; }

                int TotalItems() const { return added + removed + hash_changed + meta_changed + renamed; }

                /// 一行摘要，供日志与 GUI 状态栏复用
                AnsiString FormatOneLine() const;

            };//struct PackDiffSummary

            /// 一次「更新资源包清单」的全部输入。默认值即 CLI 的默认行为。
            struct UpdatePackOptions
            {
                OSString   root;                 ///<资源包目录
                AnsiString algo_override;        ///<非空 = 强制该算法全量重算
                bool       compute_hash = true;  ///<false = 只结构对拍（快，无指纹）
                bool       write_id     = false; ///<向缺首行 ID 的源文件注入 id = "..."
                bool       check_only   = false; ///<true = 绝不写盘

            };//struct UpdatePackOptions

            /// 一次更新的结果
            struct UpdatePackResult
            {
                PackDiffSummary   diff;
                AssetIndexTable   new_table;      ///<写回（或将要写回）的索引
                AssetManifestInfo old_manifest;   ///<原清单头（新建时为空）
                AnsiString        canonical_algo;
                bool              had_manifest = false;
                bool              wrote_manifest = false;
                int               id_injected = 0;
                OSString          manifest_path;

            };//struct UpdatePackResult

            // ── 算法名（唯一来源：CMHash 的注册表，本模块不抄一份名单）────────

            /// 逐一列出 CMHash 提供的算法
            template<typename Fn>
            void ForEachAlgorithm(Fn &&fn)
            {
                for (size_t i = 0; i < util::hash::GetAlgorithmCount(); ++i)
                {
                    util::hash::Algorithm algo;

                    if (util::hash::GetAlgorithmAt(i, algo))
                        fn(algo);
                }
            }

            /// "XXH3-128 / BLAKE3 / ..." —— 错误提示与 GUI 下拉框共用
            AnsiString JoinAlgorithmNames();

            /// 算法 → 清单里写的规范名（不做本地映射，名称即 CMHash 的名称）
            AnsiString CanonicalAlgorithmName(util::hash::Algorithm algo);

            /// 名 → 规范名；失败时 out_error 附上可选清单
            bool NormalizeAlgorithmName(const AnsiString &name, AnsiString &out_canonical,
                                        AnsiString *out_error = nullptr);

            // ── 内容哈希 ────────────────────────────────────────────────────

            /**
             * 计算单个文件的内容哈希，输出小写十六进制。
             *
             * 走 `hgl::util::hash::HashFileHex()`：可流式累加的算法按 64KB 分块读取，
             * 一次性算法由它按受控上限整块读入。调用方不再自己持有任何读盘逻辑。
             */
            bool ComputeFileContentHash(const OSString &filename, util::hash::Algorithm algo,
                                        AnsiString &out_hex, AnsiString *out_error = nullptr);

            // ── 扫描与对拍 ──────────────────────────────────────────────────

            /**
             * 读 <root>/.asset_manifest.toml。
             *
             * out_found=false 表示文件本来就不存在（新包），不算失败；
             * 其他错误（语法坏、权限）返回 false 且填 out_error。
             */
            bool LoadPackManifest(const OSString &root, AssetIndexTable &out_table,
                                 AssetManifestInfo &out_info, bool &out_found,
                                 AnsiString *out_error = nullptr);

            /**
             * 扫描目录建立工作索引（不落盘）。
             *
             * 刻意复用 `CreateSourceByFilesystem`：工具与运行期一旦对「什么算资产」
             * 有分歧，清单就会在两者之间反复抖动，而那种抖动极难定位。
             */
            bool ScanPackDirectory(const OSString &root, const AnsiString &canonical_algo,
                                  AssetIndexTable &out_table, AnsiString *out_error = nullptr);

            /**
             * 对拍 old_table 与 work_table，并（可选）逐文件算内容哈希。
             *
             * work_table 会被就地补上 content_hash。改名判定用内容哈希配对，
             * 因此 compute_hash=false 时 renamed 恒为 0（无从判断）。
             */
            bool DiffPackTables(const OSString &root, const AssetIndexTable &old_table,
                               AssetIndexTable &inout_work, util::hash::Algorithm algo,
                               bool compute_hash, PackDiffSummary &out_diff,
                               IDiffObserver *observer);

            /// 向缺失首行内嵌 ID 的源文件写回 id = "..."，返回真正写入的个数
            int InjectSourceFileIDs(const OSString &root, const AssetIndexTable &table);

            /**
             * 写回清单（原子替换）。同时把 version / hash_algorithm / updated_at
             * 归位；pack_name 缺失时用目录名补齐。
             */
            bool WritePackManifest(const OSString &root, const AssetIndexTable &table,
                                  AssetManifestInfo &inout_info, const AnsiString &canonical_algo,
                                  AnsiString *out_error = nullptr);

            /**
             * 一条龙：读清单 → 定算法 → 扫目录 → 对拍哈希 → （非 check_only）写回。
             *
             * CLI 与 GUI 都只调这一个函数，保证两者结论一致。
             * 返回值只表示「流程跑通了」；一致性看 out_result.diff。
             */
            bool UpdatePack(const UpdatePackOptions &opt, UpdatePackResult &out_result,
                           IDiffObserver *observer = nullptr, AnsiString *out_error = nullptr);

        }//namespace tools
    }//namespace asset
}//namespace hgl
