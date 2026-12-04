// ManifestOps —— 资源包清单内核实现。见 ManifestOps.h 顶部的设计说明。
//
// 本文件只做「算与判」，不做「说与展示」：所有逐项差异通过 IDiffObserver 交回调用方。
// AssetManifestTool（CLI）与 AssetPackManager（Qt）共用这一份判定逻辑。
#include "ManifestOps.h"

#include <hgl/asset/AssetSource.h>

#include <hgl/filesystem/FileSystem.h>
#include <hgl/log/Log.h>
#include <hgl/time/Time.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/utf.h>
#include <hgl/util/hash/HashFile.h>

namespace hgl
{
    namespace asset
    {
        namespace tools
        {
            namespace
            {
                /// 临时挂载名。带双下划线前缀，避免与工程里真实的包裹名冲突。
                constexpr const char *kScanMountName = "__manifest_ops__";

                /// OSString / U8String → AnsiString（日志与哈希值都是窄字符域）
                AnsiString Narrow(const OSString &str)
                {
                    const U8String u8 = ToU8String(str);

                    return AnsiString(reinterpret_cast<const char *>(u8.c_str()), u8.Length());
                }

                AnsiString Narrow(const U8String &str)
                {
                    return AnsiString(reinterpret_cast<const char *>(str.c_str()), str.Length());
                }

                /// 取文件后缀（小写不敏感由 IsSourceFormatSuffix 自己处理）
                U8String SuffixOf(const U8String &path)
                {
                    const int dot = path.FindRightChar(u8char('.'));

                    return (dot >= 0) ? path.SubString(dot + 1) : U8String();
                }

            }//namespace

            // ── 摘要 ────────────────────────────────────────────────────────

            AnsiString PackDiffSummary::FormatOneLine() const
            {
                            // 这一行同时出现在 CLI 日志、GUI 状态条与表格「差异」列里，
                            // 所以保持与界面一致的中文口径。
                            //
                            // 这里用普通窄字面量而不是 u8"…"：`String` 的 operator+ 没有
                            // char8_t 重载，而全局 /utf-8 已经让窄字面量的执行字符集就是
                            // UTF-8，两者字节完全相同。
                            AnsiString text = AnsiString("新增 ") + AnsiString::numberOf(added)
                                            + AnsiString(" / 已删 ") + AnsiString::numberOf(removed)
                                            + AnsiString(" / 内容变化 ") + AnsiString::numberOf(hash_changed)
                                            + AnsiString(" / 元信息变化 ") + AnsiString::numberOf(meta_changed)
                                            + AnsiString(" / 改名 ") + AnsiString::numberOf(renamed)
                                            + AnsiString(" / 哈希失败 ") + AnsiString::numberOf(hash_failed);

                if (algo_changed)
                                text += AnsiString(" / 哈希算法已变更");

                return text;
            }

            // ── 算法名 ──────────────────────────────────────────────────────

            AnsiString JoinAlgorithmNames()
            {
                AnsiString result;

                ForEachAlgorithm([&result](util::hash::Algorithm algo)
                {
                    if (!result.IsEmpty())
                        result += " / ";

                    result += util::hash::GetName(algo);
                });

                return result;
            }

            AnsiString CanonicalAlgorithmName(util::hash::Algorithm algo)
            {
                const char *name = util::hash::GetName(algo);

                return (name && *name) ? AnsiString(name) : AnsiString(kDefaultContentHashAlgorithm);
            }

            bool NormalizeAlgorithmName(const AnsiString &name, AnsiString &out_canonical,
                                       AnsiString *out_error)
            {
                out_canonical.Clear();

                util::hash::Algorithm algo = util::hash::Algorithm::XXH3_128;

                if (!util::hash::TryParseAlgorithm(name.c_str(), algo))
                {
                    if (out_error)
                    {
                        *out_error = "unknown hash algorithm: " + name
                                   + " (available, case-sensitive): " + JoinAlgorithmNames();
                    }

                    return false;
                }

                out_canonical = CanonicalAlgorithmName(algo);
                return true;
            }

            // ── 内容哈希 ────────────────────────────────────────────────────

            bool ComputeFileContentHash(const OSString &filename, util::hash::Algorithm algo,
                                       AnsiString &out_hex, AnsiString *out_error)
            {
                out_hex.Clear();

                if (out_error)
                    out_error->Clear();

                const size_t digest_size = util::hash::GetDigestSize(algo);

                if (digest_size == 0)
                {
                    if (out_error)
                        *out_error = "algorithm has no digest size: " + CanonicalAlgorithmName(algo);
                    return false;
                }

                // 最长摘要 64 字节 = 128 个十六进制字符，留一位结尾 0
                char text[129];

                if (!util::hash::HashFileHex(algo, filename, text, sizeof(text)))
                {
                    if (out_error)
                        *out_error = "hash read/compute failed: " + Narrow(filename);
                    return false;
                }

                out_hex = AnsiString(text, static_cast<int>(digest_size * 2));
                return true;
            }

            // ── 读清单 ──────────────────────────────────────────────────────

            bool LoadPackManifest(const OSString &root, AssetIndexTable &out_table,
                                 AssetManifestInfo &out_info, bool &out_found,
                                 AnsiString *out_error)
            {
                out_found = false;

                if (out_error)
                    out_error->Clear();

                const ManifestLoadResult res = LoadAssetManifest(GetAssetManifestPath(root),
                                                                out_table, out_info, out_error);

                if (res == ManifestLoadResult::Success)
                {
                    out_found = true;
                    return true;
                }

                // 「还没有清单」是新建包的正常状态，不是错误；其余都当真。
                if (res == ManifestLoadResult::FileNotFound)
                    return true;

                if (out_error && out_error->IsEmpty())
                    *out_error = "manifest load failed";

                return false;
            }

            // ── 扫目录 ──────────────────────────────────────────────────────

            bool ScanPackDirectory(const OSString &root, const AnsiString &canonical_algo,
                                  AssetIndexTable &out_table, AnsiString *out_error)
            {
                if (out_error)
                    out_error->Clear();

                // save_manifest 关掉：写盘由调用方在算完哈希之后统一做一次，否则会先
                // 落一份「没有哈希」的中间清单、再落一份完整的，白写一次。
                //
                // load_manifest 必须开：AssetID 是 UUIDv7（时间戳+随机数），**不是**从
                // 路径派生的，重扫一次就会换一批新 id。关掉它，清单里的老 id 无从复用，
                // 对拍出来就是「全部新增 + 全部删除」，写盘后所有跨资产引用瞬间断链。
                AssetsSourceMountOptions mount_options;

                mount_options.build_index   = true;
                mount_options.load_manifest = true;
                mount_options.save_manifest = false;

                AssetSource *source = CreateSourceByFilesystem(AnsiString(kScanMountName),
                                                              root, true, mount_options);

                if (!source || !source->GetIndexTable())
                {
                    if (source)
                        UnregisterAssetsSource(AnsiString(kScanMountName));

                    if (out_error)
                        *out_error = "cannot index directory: " + Narrow(root);

                    return false;
                }

                out_table.CopyFrom(*source->GetIndexTable());
                out_table.SetHashAlgorithm(canonical_algo);

                // 解注册即释放（CreateSourceByFilesystem 的所有权交给了挂载表）
                UnregisterAssetsSource(AnsiString(kScanMountName));

                return true;
            }

            // ── 对拍 + 哈希 ─────────────────────────────────────────────────

            bool DiffPackTables(const OSString &root, const AssetIndexTable &old_table,
                               AssetIndexTable &inout_work, util::hash::Algorithm algo,
                               bool compute_hash, PackDiffSummary &out_diff,
                               IDiffObserver *observer)
            {
                ManagedArray<AssetIndexEntry> entries;

                inout_work.GetAllEntries(entries);

                // 「新增」「已删」要等配对完才能定性（重命名会同时产生一加一删），
                // 所以先把两侧收进临时表，最后统一上报。表按 id 索引，内存开销是
                // 条目本身，与全量扫描同量级。
                AssetIndexTable added, removed;

                for (int i = 0; i < entries.GetCount(); ++i)
                {
                    AssetIndexEntry &entry = *entries[i];

                    AssetIndexEntry old_entry;

                    const bool existed = old_table.FindByID(entry.id, old_entry);

                    if (!existed)
                    {
                        // 先只记账：重命名会同时留下「一加一删」，配对成功后要退位，
                        // 而且要等 content_hash 算完再入表，否则配对拿不到指纹。
                        ++out_diff.added;
                    }
                    else if (old_entry.size != entry.size || old_entry.mtime != entry.mtime)
                    {
                        ++out_diff.meta_changed;

                        if (observer)
                            observer->OnDiffItem("已改", entry);
                    }

                    if (!compute_hash)
                    {
                        if (!existed)
                            added.AddOrUpdate(entry);

                        continue;
                    }

                    const OSString full = filesystem::JoinPathWithFilename(root,
                                                        ToOSString(entry.physical_path));

                    AnsiString hex;

                    if (!ComputeFileContentHash(full, algo, hex))
                    {
                        ++out_diff.hash_failed;

                        if (observer)
                            observer->OnDiffItem("哈希失败", entry);

                        entry.content_hash.Clear();
                    }
                    else
                    {
                        if (existed && !(old_entry.content_hash == hex))
                        {
                            ++out_diff.hash_changed;

                            if (observer)
                                observer->OnDiffItem("内容变", entry);
                        }

                        entry.content_hash = hex;
                    }

                    inout_work.AddOrUpdate(entry);

                    // 指纹写进去了再入「新增」表，否则下面的重命名配对看不到它。
                    if (!existed)
                        added.AddOrUpdate(entry);
                }

                {
                    ManagedArray<AssetIndexEntry> old_entries;

                    old_table.GetAllEntries(old_entries);

                    for (int i = 0; i < old_entries.GetCount(); ++i)
                    {
                        AssetIndexEntry probe;

                        if (inout_work.FindByID(old_entries[i]->id, probe))
                            continue;

                        ++out_diff.removed;
                        removed.AddOrUpdate(*old_entries[i]);
                    }
                }

                if (!compute_hash)
                    return true;   // 没有指纹就无从判断重命名

                // 重命名识别：AssetID 是 UUIDv7（时间戳+随机），靠清单按路径记名才活下来，
                // 所以改个名在 id 维度就是一次「一加一删」。按内容指纹把它们配上对，
                // GUI 才不会把一次移动显示成两个丢失事件。
                // 同内容多副本只配对一次，其余仍按新增/已删上报（偏保守，不误报）。
                UnorderedMap<AnsiString, AssetID> removed_by_hash;

                ManagedArray<AssetIndexEntry> removed_entries;

                removed.GetAllEntries(removed_entries);

                for (int i = 0; i < removed_entries.GetCount(); ++i)
                {
                    const AssetIndexEntry &e = *removed_entries[i];

                    if (e.content_hash.IsEmpty())
                        continue;

                    removed_by_hash.Add(e.content_hash, e.id);
                }

                ManagedArray<AssetIndexEntry> added_entries;

                added.GetAllEntries(added_entries);

                for (int i = 0; i < added_entries.GetCount(); ++i)
                {
                    const AssetIndexEntry &e = *added_entries[i];

                    if (e.content_hash.IsEmpty())
                        continue;

                    AssetID old_id;

                    if (!removed_by_hash.Get(e.content_hash, old_id))
                        continue;

                    AssetIndexEntry old_entry;

                    if (!old_table.FindByID(old_id, old_entry))
                        continue;

                    // 配对成立：一加一删各自退一位，改记一次重命名
                    --out_diff.added;
                    --out_diff.removed;
                    ++out_diff.renamed;

                    added.RemoveByID(e.id);
                    removed.RemoveByID(old_entry.id);

                    if (observer)
                        observer->OnDiffItem("改名", e);
                }

                // 剩下没配到对的就按字面上报
                added.GetAllEntries(added_entries);

                for (int i = 0; i < added_entries.GetCount(); ++i)
                {
                    if (observer)
                        observer->OnDiffItem("新增", *added_entries[i]);
                }

                removed.GetAllEntries(removed_entries);

                for (int i = 0; i < removed_entries.GetCount(); ++i)
                {
                    if (observer)
                        observer->OnDiffItem("已删", *removed_entries[i]);
                }

                return true;
            }

            // ── 源文件首行 ID ───────────────────────────────────────────────

            int InjectSourceFileIDs(const OSString &root, const AssetIndexTable &table)
            {
                ManagedArray<AssetIndexEntry> entries;

                table.GetAllEntries(entries);

                int injected = 0;

                for (int i = 0; i < entries.GetCount(); ++i)
                {
                    const AssetIndexEntry &entry = *entries[i];

                    const U8String rel = entry.HasSourceFile() ? entry.source_file : entry.physical_path;

                    if (!IsSourceFormatSuffix(SuffixOf(rel)))
                        continue;

                    const OSString full = filesystem::JoinPathWithFilename(root, ToOSString(rel));

                    if (InjectAssetIDToSourceFile(full, entry.id))
                        ++injected;
                }

                return injected;
            }

            // ── 写回 ────────────────────────────────────────────────────────

            bool WritePackManifest(const OSString &root, const AssetIndexTable &table,
                                  AssetManifestInfo &inout_info, const AnsiString &canonical_algo,
                                  AnsiString *out_error)
            {
                inout_info.version        = kAssetManifestVersion;
                inout_info.hash_algorithm = canonical_algo;
                inout_info.updated_at     = hgl::GetUnixTimestampSec();

                if (inout_info.pack_name.IsEmpty())
                {
                    // 包名取目录名：它是给人看的标识；缺失时留空会让清单看起来像残缺。
                    inout_info.pack_name = Narrow(root);
                }

                return SaveAssetManifest(GetAssetManifestPath(root), table, inout_info, out_error);
            }

            // ── 一条龙 ──────────────────────────────────────────────────────

            bool UpdatePack(const UpdatePackOptions &opt, UpdatePackResult &out_result,
                           IDiffObserver *observer, AnsiString *out_error)
            {
                if (out_error)
                    out_error->Clear();

                if (opt.root.IsEmpty() || !filesystem::IsDirectory(opt.root.c_str()))
                {
                    if (out_error)
                        *out_error = "pack directory not found: " + Narrow(opt.root);
                    return false;
                }

                out_result.diff           = PackDiffSummary();
                out_result.canonical_algo.Clear();
                out_result.had_manifest   = false;
                out_result.wrote_manifest = false;
                out_result.id_injected    = 0;
                out_result.old_manifest   = AssetManifestInfo();
                out_result.new_table.Clear();
                out_result.manifest_path  = GetAssetManifestPath(opt.root);

                // ── 1. 读旧清单：既是对拍基准，也是差异报告的对照物 ──────────
                AssetIndexTable old_table;
                bool found = false;

                if (!LoadPackManifest(opt.root, old_table, out_result.old_manifest,
                                     found, out_error))
                {
                    if (out_error)
                        *out_error = "manifest load failed: " + *out_error;
                    return false;
                }

                out_result.had_manifest = found;

                // ── 2. 决定包级算法 ─────────────────────────────────────────
                //
                // 优先级：显式指定 > 清单里记录的 > 模块缺省（XXH3-128）。
                AnsiString wanted = opt.algo_override;

                if (wanted.IsEmpty())
                    wanted = found ? out_result.old_manifest.hash_algorithm
                                  : AnsiString(kDefaultContentHashAlgorithm);

                if (wanted.IsEmpty())
                    wanted = kDefaultContentHashAlgorithm;

                if (!NormalizeAlgorithmName(wanted, out_result.canonical_algo, out_error))
                    return false;

                // 包级算法变化本身就意味着「清单不再代表当前配置」，必须计入差异，
                // 否则只改了 --algo 时会被误判成一致。
                out_result.diff.algo_changed = found
                        && !(out_result.old_manifest.hash_algorithm == out_result.canonical_algo);

                // ── 3. 复用运行期的扫描 ──────────────────────────────────────
                const int old_count = old_table.GetCount();

                if (!ScanPackDirectory(opt.root, out_result.canonical_algo,
                                      out_result.new_table, out_error))
                {
                    if (out_error)
                        *out_error = "scan failed: " + *out_error;
                    return false;
                }

                // ── 4~6. 对拍 + 逐文件哈希 ───────────────────────────────────
                util::hash::Algorithm algo = util::hash::Algorithm::XXH3_128;

                if (!util::hash::TryParseAlgorithm(out_result.canonical_algo.c_str(), algo))
                {
                    if (out_error)
                        *out_error = "algorithm vanished from registry: " + out_result.canonical_algo;
                    return false;
                }

                if (!DiffPackTables(opt.root, old_table, out_result.new_table, algo,
                                   opt.compute_hash, out_result.diff, observer))
                {
                    if (out_error)
                        *out_error = "diff failed";
                    return false;
                }

                GLogInfo(u8"扫描完成：%d 个资产（清单原有 %d 项）",
                         out_result.new_table.GetCount(), old_count);

                // ── 7. 写回 ─────────────────────────────────────────────────
                if (opt.check_only)
                    return true;

                if (opt.write_id)
                    out_result.id_injected = InjectSourceFileIDs(opt.root, out_result.new_table);

                AssetManifestInfo save_info = out_result.old_manifest;

                if (!WritePackManifest(opt.root, out_result.new_table, save_info,
                                      out_result.canonical_algo, out_error))
                {
                    if (out_error)
                        *out_error = "write manifest failed: " + *out_error;
                    return false;
                }

                out_result.wrote_manifest = true;
                return true;
            }

        }//namespace tools
    }//namespace asset
}//namespace hgl
