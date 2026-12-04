// AssetManifestTool —— 目录包裹清单的离线校验与内容哈希工具。
//
// ── 它为什么必须是一个独立程序 ────────────────────────────────────────────
//
// 运行期挂载只做「浅校验」：扫一遍目录、比对 size 与 mtime、该复用的身份复用、
// 该作废的哈希作废。它**绝不**读文件内容 —— 一个十万级资产的工程如果每次启动
// 都把每个资产读一遍算 XXH3-128，冷启动会从毫秒级掉到分钟级。
//
// 但内容指纹总得有人算，而且必须在「能容忍慢」的时机算：
//   · 进版本库之前，确认「这份清单描述的就是当前这批文件」；
//   · 出包（Cook）之前，把内容哈希写进包头，让运行期能走「不读内容也能
//     判断变没变」的快路径；
//   · CI 里作为一致性闸门（`--check-only` 差异即非零退出码）。
//
// 这三件事的共同点是「不该由引擎运行时承担」，因此独立成工具。
//
// ── 它做的事 ──────────────────────────────────────────────────────────────
//
//   <dir>/.asset_manifest.toml   读入（不存在则视为空清单）
//   <dir>/**                     递归找资产
//
//   ── 复用运行期同一套扫描与对拍（挂载一个 save_manifest=false 的临时包裹）
//   ── 只为「当前这批文件」保留身份：新增的分配新 UUID，消失的条目自然淘汰
//   ── 按**包级**算法（默认 XXH3-128）逐文件计算内容哈希
//   ── 输出差异报告；非 --check-only 时原子写回清单
//
// 真正的活儿全在 `hgl::asset::tools::UpdatePack()`（AssetToolsCommon 内核）里：
// 本文件只负责命令行解析与打印。内核同时被图形界面的「资源包管理器」和回归
// 测试调用，三条入口共用同一套判定，不会出现「CLI 说一致、GUI 说有差异」。
//
// 刻意复用 `CreateSourceByFilesystem` 而不是自己再写一遍扫描：
// 工具与运行期一旦对「什么算资产」有分歧，清单就会在两者之间反复抖动，
// 而那种抖动极难定位（每次都「看起来只是重排了一下」）。
#include "ManifestOps.h"

#include <hgl/asset/AssetIndex.h>
#include <hgl/asset/AssetManifest.h>
#include <hgl/asset/AssetSource.h>
#include <hgl/asset/AssetID.h>

#include <hgl/filesystem/FileSystem.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/time/Time.h>
#include <hgl/utf.h>
#include <hgl/util/hash/Hash.h>
#include <hgl/util/hash/HashFile.h>

#include <cstring>

namespace
{
    using namespace hgl;
    using namespace hgl::asset;
    using namespace hgl::asset::tools;

    /// 报告里逐项列出的上限。一份几千行的清单刷满终端反而看不见真正重要的那几行。
    constexpr int kListLimit = 40;

    struct Options
    {
        OSString   root;
        bool       check_only   = false;
        bool       compute_hash = true;
        bool       write_id     = false;  ///<可选向源文件写回首行内嵌 ID
        AnsiString algo_name;             ///<非空 = 强制该算法全量重算
    };

    AnsiString Narrow(const OSString &str)
    {
        const U8String u8 = ToU8String(str);

        return AnsiString(reinterpret_cast<const char *>(u8.c_str()), u8.Length());
    }

    AnsiString Narrow(const U8String &str)
    {
        return AnsiString(reinterpret_cast<const char *>(str.c_str()), str.Length());
    }

    /// 内核只给计数与条目，往哪儿输出由调用方决定：这里逐项打日志并自行截断。
    struct LogDiffObserver : public IDiffObserver
    {
        int listed = 0;

        void OnDiffItem(const char *kind, const AssetIndexEntry &entry) override
        {
            ++listed;

            if (listed > kListLimit)
                return;

            GLogInfo(u8"  [%s] %s",
                     kind,
                     Narrow(MakeIndexPathKey(entry.type, entry.logical_path)).c_str());
        }

        void FlushOverflow() const
        {
            if (listed > kListLimit)
                GLogInfo(u8"  …… 另有 %d 项未列出", listed - kListLimit);
        }
    };//struct LogDiffObserver

    // ── 参数 ────────────────────────────────────────────────────────────────

    void PrintUsage()
    {
        GLogInfo(u8"用法：AssetManifestTool <目录> [选项]");
        GLogInfo(u8"");
        GLogInfo(u8"  --check-only        只校验不写回；发现差异时以退出码 1 结束（CI 用）");
        GLogInfo(u8"  --update            校验并写回清单（默认）");
        GLogInfo(u8"  --no-hash           跳过内容哈希，只做结构校验（快，但不产生指纹）");
        GLogInfo(u8"  --write-id          向缺失首行内嵌 ID 的源文件（如 *.toml）写回 id = \"...\"");
        GLogInfo(u8"  --algo <NAME>       强制换用该算法全量重算（亦支持 --algo=<NAME>）");
        GLogInfo(u8"  -h, --help          显示本帮助");
        GLogInfo(u8"");
        GLogInfo(u8"内容哈希算法是**包级**属性，写在清单头部的 hash_algorithm；");
        GLogInfo(u8"未指定时沿用清单里的值，清单不存在时默认用 XXH3-128。");
        GLogInfo(u8"");
        GLogInfo(u8"可选算法（来自 CMHash，名称区分大小写）：%s", JoinAlgorithmNames().c_str());
    }

    bool ParseArgs(int argc, char **argv, Options &opt)
    {
        for (int i = 1; i < argc; ++i)
        {
            const char *arg = argv[i];

            if (!arg || !*arg)
                continue;

            if (arg[0] != '-')
            {
                if (!opt.root.IsEmpty())
                {
                    GLogError(u8"只能指定一个目录");
                    return false;
                }

                opt.root = ToOSString(arg);
                continue;
            }

            if (std::strcmp(arg, "-h") == 0 || std::strcmp(arg, "--help") == 0)
                return false;

            if (std::strcmp(arg, "--check-only") == 0)
            {
                opt.check_only = true;
                continue;
            }

            if (std::strcmp(arg, "--update") == 0)
            {
                opt.check_only = false;
                continue;
            }

            if (std::strcmp(arg, "--no-hash") == 0)
            {
                opt.compute_hash = false;
                continue;
            }

            if (std::strcmp(arg, "--write-id") == 0)
            {
                opt.write_id = true;
                continue;
            }

            if (std::strncmp(arg, "--algo=", 7) == 0)
            {
                opt.algo_name = AnsiString(arg + 7);
                continue;
            }

            if (std::strcmp(arg, "--algo") == 0)
            {
                if (i + 1 < argc && argv[i + 1] && argv[i + 1][0] != '-')
                {
                    opt.algo_name = AnsiString(argv[++i]);
                    continue;
                }
                else
                {
                    GLogError(u8"--algo 缺少参数值");
                    return false;
                }
            }

            GLogError(u8"未知选项：%s", arg);
            return false;
        }

        if (opt.root.IsEmpty())
        {
            GLogError(u8"必须指定一个目录");
            return false;
        }

        return true;
    }

    // ── 主流程 ──────────────────────────────────────────────────────────────

    int RunTool(const Options &opt)
    {
        if (!filesystem::IsDirectory(opt.root.c_str()))
        {
            GLogError(u8"目录不存在：%s", Narrow(opt.root).c_str());
            return 2;
        }

        // 读清单 → 定算法 → 扫描 → 哈希 → 对拍 →（除非 --check-only）写回，
        // 全在 AssetToolsCommon 内核里做；GUI 与回归测试走的是同一个函数。
        UpdatePackOptions kopt;

        kopt.root          = opt.root;
        kopt.algo_override = opt.algo_name;
        kopt.compute_hash  = opt.compute_hash;
        kopt.write_id      = opt.write_id;
        kopt.check_only    = opt.check_only;

        UpdatePackResult  kres;
        AnsiString        error;
        LogDiffObserver   observer;

        if (!UpdatePack(kopt, kres, &observer, &error))
        {
            GLogError(u8"处理失败：%s", error.c_str());
            return 2;
        }

        observer.FlushOverflow();

        GLogInfo(u8"%s", kres.diff.FormatOneLine().c_str());
        GLogInfo(u8"包级哈希算法：%s", kres.canonical_algo.c_str());

        if (kres.diff.algo_changed)
            GLogInfo(u8"  （算法已变更：清单里记录的是 %s）", kres.old_manifest.hash_algorithm.c_str());

        if (kres.id_injected > 0)
            GLogInfo(u8"--write-id: 已确认/安全写入 %d 个源文件的首行 ID", kres.id_injected);

        if (kres.wrote_manifest)
            GLogInfo(u8"已写回：%s", Narrow(kres.manifest_path).c_str());

        if (kres.diff.IsClean())
            GLogInfo(u8"清单与目录一致");

        // CI 的闸门只看两件事：有没有差异、有没有算不出来。任何一项都意味着
        // 这份清单不能代表当前这批文件。
        if (opt.check_only)
        {
            if (!kres.diff.IsClean())
            {
                GLogError(u8"--check-only：清单与目录不一致");
                return 1;
            }

            return 0;
        }

        return kres.diff.hash_failed != 0 ? 1 : 0;
    }
}//namespace

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(OS_TEXT("AssetManifestTool"));

    Options opt;

    if (!ParseArgs(argc, argv, opt))
    {
        PrintUsage();
        return 2;
    }

    return RunTool(opt);
}
