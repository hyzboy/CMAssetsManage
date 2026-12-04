/**------------------------------------------------------------------------\
|  AssetToolsCommon —— 资源包管理器数据模型实现（Qt-free）
|
|  这里只做「状态」与「决策」，真正的扫描/比对/写盘都在 ManifestOps，
|  挂载表的读写在 MountTable。三段分开是为了让 CLI、GUI、单测共用同一套判断。
\*------------------------------------------------------------------------*/

#include "PackManagerModel.h"

#include <hgl/asset/AssetManifest.h>
#include <hgl/asset/AssetSource.h>
#include <hgl/asset/AssetURI.h>
#include <hgl/filesystem/EnumFile.h>
#include <hgl/filesystem/Filename.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/log/Log.h>
#include <hgl/time/Time.h>
#include <hgl/type/Smart.h>
#include <hgl/utf.h>

namespace hgl
{
namespace asset
{
namespace tools
{

namespace
{

    /// OSString（Windows 下是 UTF-16）→ AnsiString（按 UTF-8 字节存）。
    /// 模型内部一律用窄串做 key 和显示，路径本身仍然是 OSString。
    AnsiString Narrow(const OSString &str)
    {
        if (str.IsEmpty())
            return AnsiString();

        const U8String u8 = ToU8String(str);

        return AnsiString(reinterpret_cast<const char *>(u8.c_str()), u8.Length());
    }

    /// AnsiString（本模块内一律按 UTF-8 字节存）→ U8String。Narrow() 的反向。
    U8String ToU8(const AnsiString &str)
    {
        if (str.IsEmpty())
            return U8String();

        return U8String(reinterpret_cast<const u8char *>(str.c_str()), str.Length());
    }

    /// U8String → AnsiString。两边都是 UTF-8，只换类型不改字节，
    /// 所以不必像 Narrow(OSString) 那样过一遍 ToU8String。
    AnsiString Narrow(const U8String &str)
    {
        if (str.IsEmpty())
            return AnsiString();

        return AnsiString(reinterpret_cast<const char *>(str.c_str()), str.Length());
    }

    /// 相对路径的目录部分（`/` 分隔，顶层返回空串）。传的是文件 rel。
    AnsiString DirPart(const AnsiString &rel)
    {
        const int slash = rel.FindRightChar('/');

        if (slash < 0)
            return AnsiString();

        return rel.SubString(0, slash);
    }

    /// `a` 是否等于 `b` 或位于 `b` 之下（都归一化成 `/` 分隔、不含尾分隔符）。
    /// 空 `b` = 根，任何路径都算在内。
    bool SameOrUnder(const AnsiString &a, const AnsiString &b)
    {
        if (b.IsEmpty())
            return true;

        if (a.Length() < b.Length())
            return false;

        if (!a.StartsWithIgnoreCase(b.c_str()))
            return false;

        return (a.Length() == b.Length()) || (a[b.Length()] == '/');
    }

    /// 取文件名的最后一段后缀（不带点）。
    ///
    /// 这里刻意**不用** hgl::filesystem::GetExtension()：它调用的是
    /// String::FindRightChar(int off, T ch)，而该重载的 off 含义是「从末尾跳过
    /// 多少个字符」（见 CMCoreType/inc/hgl/type/Str.Search.h:416），不是「起始
    /// 下标」。GetExtension 传的是 end-1，等于只扫描首字符，于是
    /// "hero.geo.toml" 这类普通名字一律返回空串。FindRightChar(T ch)（无偏移
    /// 重载）才是真正的「最后一个点」。
    ///
    /// 首个点在 0 号位（如 `.gitignore`、`.asset_manifest.toml`）视为无后缀。
    AnsiString SuffixOfName(const OSString &name)
    {
        const int len = name.Length();
        const int dot = name.FindRightChar('.');

        if (dot <= 0 || dot + 1 >= len)
            return AnsiString();

        return Narrow(name.SubString(dot + 1, len - dot - 1));
    }

    /// 没有 String::EqualIgnoreCase，用「长度相同 + 前缀忽略大小写」等价实现。
    bool EqualFold(const AnsiString &a, const char *b)
    {
        const AnsiString bb(b);

        if (a.Length() != bb.Length())
            return false;

        return a.StartsWithIgnoreCase(bb.c_str());
    }

    /// 资产后缀白名单。「这个目录像不像资产目录」只看真实存在的文件后缀，
    /// 绝不去猜目录名 —— 猜错一次的代价是用户把整个工程目录登记成了资源包。
    bool LooksAssetExt(const AnsiString &ext)
    {
        static const char *kExt[] =
        {
            "png", "jpg", "jpeg", "tga", "bmp", "dds", "ktx", "ktx2", "exr", "hdr", "webp",
            "glb", "gltf", "fbx", "obj", "mtl", "mesh", "anim",
            "hlsl", "glsl", "spv", "comp", "vert", "frag", "shader", "slang",
            "ogg", "wav", "mp3", "flac",
            "json", "xml", "ini", "cfg", "conf", "material", "mat", "model", "prefab", "asset",
            "ttf", "otf", "fnt", "ttf.toml",
            // 引擎的声明式资产全部走 `.xxx.toml`（geo/mtldata/recipe…），见 DeriveLogical。
            "toml", "geo.toml", "mtldata.toml", "recipe.toml",
        };

        if (ext.IsEmpty())
            return false;

        const int n = int(sizeof(kExt) / sizeof(kExt[0]));

        for (int i = 0; i < n; ++i)
        {
            if (EqualFold(ext, kExt[i]))
                return true;
        }

        return false;
    }

    /// 扫描时永不登记的目录。`build` 出现在仓库根时体积最大，列出来纯属噪声。
    bool IsSkippedDirName(const AnsiString &name)
    {
        return EqualFold(name, ".git") ||
               EqualFold(name, ".vs")  ||
               EqualFold(name, ".cache") ||
               EqualFold(name, "build") ||
               EqualFold(name, "out")   ||
               EqualFold(name, "Bin")   ||
               EqualFold(name, "Intermediate") ||
               EqualFold(name, "__pycache__");
    }

    /// 目录全名 → 比较用 key：`\` 统一成 `/`、ASCII 转小写、去掉结尾分隔符。
    /// 大小写只对 ASCII 处理：非 ASCII 折叠需要 Unicode 表，而路径冲突真出问题时
    /// 基本都是 ASCII 段，多余的「智能」只会让 key 不稳定。
    AnsiString MakeDirKey(const OSString &dir)
    {
        const AnsiString raw = Narrow(dir);

        AnsiString out;

        for (int i = 0; i < raw.Length(); ++i)
        {
            const char c = raw[i];

            if ((c == '\\') || (c == '/'))
            {
                out.Strcat("/", 1);
                continue;
            }

            const char low = ((c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c);

            out.Strcat(&low, 1);
        }

        while ((out.Length() > 1) && (out[out.Length() - 1] == '/'))
        {
            out = out.SubString(0, out.Length() - 1);
        }

        return out;
    }

    /// 目录全名 → 展示/落盘用文本：只统一分隔符、去掉结尾分隔符，**保留大小写**。
    /// MakeDirKey 会折叠大小写，那只能用来比较；写进挂载表或显示给人看的路径
    /// 必须是原样大小写 —— Android 侧 APK 内资源名是大小写敏感的。
    AnsiString PathText(const OSString &dir)
    {
        const AnsiString raw = Narrow(dir);

        AnsiString out;

        for (int i = 0; i < raw.Length(); ++i)
        {
            const char c = raw[i];

            if ((c == '\\') || (c == '/'))
                out.Strcat("/", 1);
            else
                out.Strcat(&c, 1);
        }

        while ((out.Length() > 1) && (out[out.Length() - 1] == '/'))
        {
            out = out.SubString(0, out.Length() - 1);
        }

        return out;
    }

    /// 目录统计：文件数、总大小、最新改动时间、是否含清单、是否像有资产。
    ///
    /// EnumFile 的约定（Win 实现）：`.`/`..` 由框架跳过；`sub_folder=false` 时
    /// 每个子目录只回调 `ProcFolderEnd`（不递归）；`sub_folder=true` 时递归。
    /// 所以「列一层」和「全量统计」都只用这一个回调即可。
    class DirWalker : public filesystem::EnumFile
    {
    public:

        int64 file_count     = 0;
        int64 total_size     = 0;
        int64 newest         = 0;
        int64 manifest_mtime = 0;

        bool has_manifest = false;
        bool looks_asset  = false;
        bool saw_subdir   = false;

        /// 非空时顺便收集子目录全名（配合 sub_folder=false 就是「列一层」）
        ManagedArray<OSString> *collect;
        bool                    skip_hidden;

        /// 文件全集类型；只给文件列表用时才非空（普通统计路径零开销）
        struct SeenFile
        {
            OSString full;
            int64    size;
            int64    mtime;
        };

        ManagedArray<SeenFile> *files = nullptr;

        DirWalker(ManagedArray<OSString> *out_dirs, bool hide)
            : collect(out_dirs), skip_hidden(hide) {}

    protected:

        void ProcFile(filesystem::EnumFileConfig *, filesystem::FileInfo &fi) override
        {
            ++file_count;

            if (files)
            {
                SeenFile sf;

                sf.full  = OSString(fi.fullname);
                sf.size  = int64(fi.size);
                sf.mtime = int64(fi.mtime);

                files->Create(sf);
            }

            total_size += int64(fi.size);

            if (int64(fi.mtime) > newest)
                newest = int64(fi.mtime);

            // 清单是隐藏名文件（.asset_manifest.toml），只认这一个前缀
            if (fi.name[0] == '.')
            {
                const OSString nm(fi.name);

                if (nm.StartsWith(OS_TEXT(".asset_manifest")) && nm.EndsWith(OS_TEXT(".toml")))
                {
                    has_manifest = true;

                    if (int64(fi.mtime) > manifest_mtime)
                        manifest_mtime = int64(fi.mtime);
                }
            }

            if (!looks_asset)
                looks_asset = LooksAssetExt(SuffixOfName(OSString(fi.name)));
        }

        void ProcFolderEnd(filesystem::EnumFileConfig *cfg, filesystem::EnumFileConfig *,
                           filesystem::FileInfo &fi) override
        {
            saw_subdir = true;

            if (nullptr == collect)
                return;

            if (skip_hidden && (fi.name[0] == '.'))
                return;

            const AnsiString base = Narrow(fi.name);

            if (IsSkippedDirName(base))
                return;

            // fi.fullname 由平台实现填好（folder_name + name），比再拼一次可靠
            collect->Create(OSString(fi.fullname));

            (void)cfg;
        }
    };

    /// 把 UpdatePack 的差异回调转发给模型观察者，并做条数上限保护。
    class DiffBridge : public IDiffObserver
    {
    public:

        DiffBridge(IPackObserver *target, int limit) : to(target), max(limit) {}

        void OnDiffItem(const char *kind, const AssetIndexEntry &entry) override
        {
            if (nullptr == to)
                return;

            if ((max >= 0) && (++sent > max))
                return;

            to->OnPackDiff(kind, entry);
        }

    private:

        IPackObserver *to;
        int            max;
        int            sent = 0;
    };

    void NotifyStage(IPackObserver *observer, const char *stage, int done, int total)
    {
        if (nullptr == observer)
            return;

        PackProgress p;

        p.stage   = AnsiString(stage);
        p.done    = done;
        p.total   = total;
        p.busy    = (done < total);
        p.percent = (total > 0) ? (done * 100 / total) : -1;

        observer->OnPackProgress(p);
    }

    /// 从逗号包裹的集合（",a,b,"）里精确判断名字是否已占用。
    /// 精确匹配（连分隔符一起找）而不是找子串：否则 "res" 会被 "myres" 误判为占用。
    bool NameTaken(const AnsiString &name, const AnsiString &taken_csv)
    {
        if (name.IsEmpty())
            return true;

        const AnsiString needle = AnsiString(",") + name + AnsiString(",");

        return taken_csv.FindString(needle, 0) >= 0;
    }

    /// 生成一个不与已有名字冲突的挂载名。
    /// 冲突时加数字后缀而不是直接报错：界面里「登记为包」是批量动作，
    /// 一个重名就把整批打断体验太差。
    AnsiString MakeUniqueName(const AnsiString &base, const AnsiString &taken_csv)
    {
        AnsiString name = base;

        if (name.IsEmpty())
            name = AnsiString("pack");

        if (!IsReservedMountName(name) && !NameTaken(name, taken_csv))
            return name;

        for (int i = 2; i < 1000; ++i)
        {
            AnsiString cand = name + AnsiString("_") + AnsiString::numberOf(i);

            if (!IsReservedMountName(cand) && !NameTaken(cand, taken_csv))
                return cand;
        }

        return name;
    }

    /// 目录名 → 建议挂载名。
    AnsiString NameFromDir(const OSString &dir)
    {
        const AnsiString leaf = Narrow(filesystem::GetLastPathComponent(dir));

        return leaf.IsEmpty() ? AnsiString("pack") : leaf;
    }

    void CollectSubdirs(const OSString &dir, ManagedArray<OSString> &out, bool skip_hidden)
    {
        filesystem::EnumFileConfig cfg(dir);

        cfg.proc_folder = true;
        cfg.proc_file   = false;    // 只要目录
        cfg.sub_folder  = false;    // 一层

        DirWalker walker(&out, skip_hidden);

        walker.Enum(&cfg);
    }

    void StatDir(const OSString &dir, DirWalker &walker)
    {
        filesystem::EnumFileConfig cfg(dir);

        cfg.proc_folder = true;     // 需要递归，故目录也要处理
        cfg.proc_file   = true;
        cfg.sub_folder  = true;

        walker.Enum(&cfg);
    }

    /// 只列一层文件（子目录只回调 ProcFolderEnd，不进）。
    void ListLevel(const OSString &dir, DirWalker &walker)
    {
        filesystem::EnumFileConfig cfg(dir);

        cfg.proc_folder = true;
        cfg.proc_file   = true;
        cfg.sub_folder  = false;

        walker.Enum(&cfg);
    }

    /// 逗号分隔的已占用挂载名集合，供 MakeUniqueName 用。
    void CollectTakenNames(const PackManagerModel &model, AnsiString &out_csv)
    {
        out_csv = AnsiString(",");

        for (int i = 0; i < model.GetPackCount(); ++i)
        {
            const PackInfo *info = model.GetPack(i);

            if (nullptr == info || info->name.IsEmpty())
                continue;

            out_csv += info->name + AnsiString(",");
        }
    }

}//anonymous namespace

AnsiString PackManagerModel::DirKey(const OSString &dir)
{
    return MakeDirKey(dir);
}

OSString PackManagerModel::ResolveDir(const AnsiString &path) const
{
    return ResolveDir(ToOSString(path.c_str()));
}

OSString PackManagerModel::ResolveDir(const OSString &path) const
{
    if (path.IsEmpty())
        return workspace;

    // 绝对路径：Windows 盘符（"E:/..."）、Unix 根、UNC（"//..."）
    if ((path.Length() >= 2) && (path[1] == OS_TEXT(':')))
        return path;

    if ((path.Length() >= 1) && ((path[0] == OS_TEXT('/')) || (path[0] == OS_TEXT('\\'))))
        return path;

    return filesystem::JoinPathWithFilename(workspace, path);
}

int PackManagerModel::FindPackByDir(const OSString &dir) const
{
    int hit = -1;

    return dir_index.Get(MakeDirKey(dir), hit) ? hit : -1;
}

int PackManagerModel::FindPackByName(const AnsiString &name) const
{
    if (name.IsEmpty())
        return -1;

    for (int i = 0; i < packs.GetCount(); ++i)
    {
        if (packs[i]->name == name)
            return i;
    }

    return -1;
}

const PackInfo *PackManagerModel::GetPack(int index) const
{
    if ((index < 0) || (index >= packs.GetCount()))
        return nullptr;

    return packs[index];
}

const PackInfo *PackManagerModel::FindPack(const AnsiString &name) const
{
    const int index = FindPackByName(name);

    return (index < 0) ? nullptr : packs[index];
}

bool PackManagerModel::Init(const OSString &workspace_root, const OSString &mount_toml,
                            AnsiString *out_error)
{
    if (out_error)
        out_error->Clear();

    if (workspace_root.IsEmpty())
    {
        if (out_error)
            *out_error = "workspace root is empty";

        return false;
    }

    if (!filesystem::IsDirectory(workspace_root.c_str()))
    {
        if (out_error)
            *out_error = "workspace root does not exist: " + Narrow(workspace_root);

        return false;
    }

    workspace  = workspace_root;
    mount_path = mount_toml;

    if (algo.IsEmpty())
        algo = kDefaultContentHashAlgorithm;

    AnsiString local_error;

    if (!mount_path.IsEmpty() && filesystem::FileExist(mount_path))
    {
        if (!mounts.Load(mount_path, &local_error))
        {
            // 表读坏不能当成「没有包」：那会让界面显示一片空白，用户以为工程是空的。
            if (out_error)
                *out_error = local_error;

            return false;
        }
    }
    else
    {
        // 表不存在或读不出：给一张带标准头注释的空表，用户仍可「从目录新建包」。
        // 必须把路径一起交给 ResetNew，否则首次落盘会报「no file path」。
        mounts.ResetNew(mount_path);

        if (!mount_path.IsEmpty())
            GLogWarning(u8"挂载表不存在，将新建：%s", Narrow(mount_path).c_str());
    }

    RebuildFromMounts();

    return true;
}

void PackManagerModel::RebuildFromMounts()
{
    packs.Clear();
    dir_index.Clear();

    for (int i = 0; i < mounts.GetCount(); ++i)
    {
        const MountRecord *rec = mounts.Get(i);

        if (nullptr == rec)
            continue;

        PackInfo *info = packs.Create();

        info->name          = rec->entry.name;
        info->dir           = ResolveDir(rec->entry.root);
        info->only_read     = rec->entry.only_read;
        info->save_manifest = rec->entry.save_manifest;
        info->locked        = rec->locked;

        // 目录是否存在是 O(1) 信息，重建时顺手刷新，避免调用方在 Refresh 之前
        // 拿到默认值 false 而误判「缺目录」。完整统计仍只在 Refresh/Stat 里做。
        info->dir_exists    = filesystem::IsDirectory(info->dir.c_str());

        dir_index.Add(MakeDirKey(info->dir), packs.GetCount() - 1);
    }
}

void PackManagerModel::StatPackDirectory(PackInfo &info, const AnsiString &algo)
{
    info.dir_exists = filesystem::IsDirectory(info.dir.c_str());

    if (!info.dir_exists)
    {
        info.file_count   = 0;
        info.total_size   = 0;
        info.newest_mtime = 0;
        info.has_manifest = false;
        info.newer_than_manifest = false;

        return;
    }

    DirWalker walker(nullptr, false);

    StatDir(info.dir, walker);

    info.file_count   = walker.file_count;
    info.total_size   = walker.total_size;
    info.newest_mtime = walker.newest;
    info.has_manifest = walker.has_manifest;

    // 清单里的 updated_at 是 unix 秒，而 EnumFile 给的 mtime 是平台原生单位
    // （Win 是 FILETIME）—— 两者不同源，直接比大小是错的。
    // 所以这里用「清单文件自身的 mtime」和「包内最新文件 mtime」比，两者同一次扫描得到。
    info.newer_than_manifest = walker.has_manifest ? (walker.newest > walker.manifest_mtime)
                                                   : true;

    // manifest_time 只作展示用（清单里写的更新时间），不参与新旧判断
    AssetManifestInfo minfo;

    const OSString manifest = GetAssetManifestPath(info.dir);

    if (walker.has_manifest && filesystem::FileExist(manifest))
    {
        // LoadAssetManifest 会把条目合并进一张表；这里只要头部信息，
        // 表用完即弃（AssetIndexTable 不可拷贝，只能就地建一张）
        AssetIndexTable throwaway;

        ManifestLoadResult r = LoadAssetManifest(manifest, throwaway, minfo);

        info.manifest_time = IsSuccess(r) ? int64(minfo.updated_at) : 0;

        if (IsSuccess(r))
            info.manifest_algo = minfo.hash_algorithm;
    }
    else
    {
        info.manifest_time = 0;
    }

    info.current_algo = algo;
    info.algo_stale   = (!info.manifest_algo.IsEmpty()) && (!(info.manifest_algo == algo));
}

void PackManagerModel::Refresh(IPackObserver *observer)
{
    // 目录内容随时可能被人手改，刷新一律丢掉清单缓存，让下一次列表重读
    InvalidateManifestCache();

    NotifyStage(observer, "refresh", 0, 1);

    // 外部改过挂载表（手编文本、或别的进程保存）时重载；本地有未落盘改动就不动，
    // 否则用户的编辑会被一次刷新静默吞掉。
    if (!mounts.IsDirty() && !mount_path.IsEmpty() && filesystem::FileExist(mount_path))
    {
        AnsiString error;

        if (!mounts.Load(mount_path, &error))
        {
            GLogWarning(u8"挂载表重载失败，沿用内存中的版本：%s", error.c_str());
        }
    }

    RebuildFromMounts();

    for (int i = 0; i < packs.GetCount(); ++i)
    {
        PackInfo *info = packs[i];

        info->note.Clear();
        info->diff = PackDiffSummary();

        StatPackDirectory(*info, algo);

        info->indexed     = false;
        info->index_count = 0;

        if (info->name.IsEmpty())
            continue;

        if (!info->dir_exists)
        {
            info->note = "目录不存在";
            continue;
        }

        // 只在这里取一次实例：后端随时可能被 UnregisterAssetsSource 释放，
        // 留着指针跨函数用是悬垂。
        AssetSource *source = GetSource(info->name);

        if (nullptr == source)
        {
            info->note = "未挂载（重启引擎或点「挂载」后生效）";
            continue;
        }

        OSString root;

        // 同名挂载指向别的目录时必须说明：否则界面显示的差异其实是另一个目录的。
        if (source->GetPhysicalRoot(root) && (MakeDirKey(root) != MakeDirKey(info->dir)))
        {
            info->note = "同名挂载指向别的目录：" + Narrow(root);
            continue;
        }

        info->indexed = source->HasIndexTable();

        if (info->indexed)
        {
            const AssetIndexTable *table = source->GetIndexTable();

            info->index_count = table ? table->GetCount() : 0;
        }
    }

    NotifyStage(observer, "refresh", 1, 1);
}

bool PackManagerModel::CheckPack(int index, IPackObserver *observer, AnsiString *out_error)
{
    if (out_error)
        out_error->Clear();

    if ((index < 0) || (index >= packs.GetCount()))
    {
        if (out_error)
            *out_error = "bad pack index";

        return false;
    }

    PackInfo *info = packs[index];

    info->dir_exists = filesystem::IsDirectory(info->dir.c_str());

    if (!info->dir_exists)
    {
        info->note = "目录不存在";

        if (out_error)
            *out_error = "pack directory not found: " + Narrow(info->dir);

        return false;
    }

    NotifyStage(observer, "check", 0, 1);

    UpdatePackOptions options;

    options.root         = info->dir;
    options.algo_override = algo;
    options.compute_hash = true;    // 校验也必须算哈希，否则「内容变」永远发现不了
    options.write_id     = false;
    options.check_only   = true;

    UpdatePackResult result;

    AnsiString error;

    DiffBridge bridge(observer, 512);

    const bool ok = UpdatePack(options, result, &bridge, &error);

    info->diff          = result.diff;
    info->has_manifest  = result.had_manifest;
    info->manifest_algo = result.old_manifest.hash_algorithm;
    info->current_algo  = result.canonical_algo;
    info->algo_stale    = result.diff.algo_changed;

    if (!ok)
    {
        info->note = "检查失败";

        if (out_error)
            *out_error = error;

        return false;
    }

    if (result.diff.HasDifference())
    {
        info->note = result.diff.FormatOneLine();
    }
    else
    {
        info->note = info->has_manifest ? "与清单一致" : "尚无清单";
    }

    NotifyStage(observer, "check", 1, 1);

    return true;
}

bool PackManagerModel::ApplyPack(int index, bool with_id, IPackObserver *observer,
                                 AnsiString *out_error)
{
    // 这次调用会重写清单，缓存里的旧结论从这一刻起不可信
    InvalidateManifestCache();

    if (out_error)
        out_error->Clear();

    if ((index < 0) || (index >= packs.GetCount()))
    {
        if (out_error)
            *out_error = "bad pack index";

        return false;
    }

    PackInfo *info = packs[index];

    info->dir_exists = filesystem::IsDirectory(info->dir.c_str());

    if (!info->dir_exists)
    {
        if (out_error)
            *out_error = "pack directory not found: " + Narrow(info->dir);

        return false;
    }

    if (info->only_read && !force_writable_)
    {
        // 只读包是用户明确写进挂载表的意图，工具不该替他改。
        if (out_error)
            *out_error = "mount is read-only: " + info->name;

        info->note = "只读，未更新";

        return false;
    }

    UpdatePackOptions options;

    options.root          = info->dir;
    options.algo_override = algo;
    options.compute_hash  = true;
    options.write_id      = with_id;
    options.check_only    = false;

    UpdatePackResult result;

    AnsiString error;

    DiffBridge bridge(observer, -1);

    NotifyStage(observer, "update", 0, 1);

    const bool ok = UpdatePack(options, result, &bridge, &error);

    info->diff          = result.diff;
    info->has_manifest  = result.had_manifest;
    info->manifest_algo = result.old_manifest.hash_algorithm;
    info->current_algo  = result.canonical_algo;
    info->algo_stale    = result.diff.algo_changed;

    if (!ok)
    {
        info->note = "更新失败";

        GLogError(u8"包「%s」更新失败：%s", info->name.c_str(), error.c_str());

        if (out_error)
            *out_error = error;

        return false;
    }

    StatPackDirectory(*info, algo);

    if (!result.wrote_manifest)
    {
        info->note = "未写清单（挂载项 save_manifest=false 或无差异）";
    }
    else if (result.diff.HasDifference())
    {
        info->note = result.diff.FormatOneLine();
    }
    else
    {
        info->note = "无需更新";
    }

    if (result.id_injected > 0)
        info->note += AnsiString("，注入 ID ") + AnsiString::numberOf(result.id_injected);

    GLogInfo(u8"包「%s」更新完成：%s", info->name.c_str(), result.diff.FormatOneLine().c_str());

    NotifyStage(observer, "update", 1, 1);

    return true;
}

int PackManagerModel::ApplyAll(bool with_id, IPackObserver *observer, int *out_failed)
{
    const int total = packs.GetCount();

    int done   = 0;
    int failed = 0;

    for (int i = 0; i < total; ++i)
    {
        PackInfo *info = packs[i];

        if (nullptr == info)
            continue;

        info->dir_exists = filesystem::IsDirectory(info->dir.c_str());

        if (!info->dir_exists)
        {
            GLogWarning(u8"跳过缺目录的包「%s」", info->name.c_str());
            continue;
        }

        if (info->only_read && !force_writable_)
        {
            GLogNotice(u8"跳过只读包「%s」", info->name.c_str());
            continue;
        }

        NotifyStage(observer, "update", i, total);

        AnsiString error;

        if (ApplyPack(i, with_id, observer, &error))
            ++done;
        else
            ++failed;
    }

    NotifyStage(observer, "update", total, total);

    if (out_failed)
        *out_failed = failed;

    return done;
}

void PackManagerModel::ScanLevel(const OSString &dir, int depth, int limit, bool skip_hidden,
                                 ManagedArray<UnmanagedDir> &out, AnsiString &taken) const
{
    ManagedArray<OSString> subs;

    CollectSubdirs(dir, subs, skip_hidden);

    const AnsiString wkey = MakeDirKey(workspace);

    for (int i = 0; i < subs.GetCount(); ++i)
    {
        const OSString &sub = *(subs[i]);

        const AnsiString skey = MakeDirKey(sub);

        UnmanagedDir item;

        item.dir = sub;

        const AnsiString stext = PathText(sub);

        // rel 是给人看、也是登记时回传的目录，必须保留原始大小写
        item.rel = (stext.Length() > (wkey.Length() + 1)) ? stext.SubString(wkey.Length() + 1)
                                                         : PathText(filesystem::GetLastPathComponent(sub));

        item.suggested_name = NameFromDir(sub);

        const int owner = FindPackByDir(sub);

        if (owner >= 0)
        {
            // 这个目录已经是某个包了 —— 不列进「未打包」。
            // 但它的子目录仍要往下看一层：包内常有自成体系的子资产目录。
            if ((depth + 1) <= limit)
                ScanLevel(sub, depth + 1, limit, skip_hidden, out, taken);

            continue;
        }

        DirWalker walker(nullptr, false);

        StatDir(sub, walker);

        item.file_count = walker.file_count;
        item.total_size = walker.total_size;
        item.has_manifest = walker.has_manifest;
        item.looks_asset  = walker.looks_asset;

        // 落在某个包目录之下（但没被登记）⇒ 归父包管，不该单独成包
        for (int p = 0; p < packs.GetCount(); ++p)
        {
            const AnsiString pk = MakeDirKey(packs[p]->dir);

            if (pk.Length() <= 0)
                continue;

            if ((skey.Length() > (pk.Length() + 1)) && skey.StartsWith((pk + "/").c_str()))
            {
                item.inside_pack = true;
                item.note = "在包「" + packs[p]->name + "」内";
                break;
            }
        }

        // 反过来：这个目录里套着别的挂载点，登记它会和已有条目抢路径
        for (int m = 0; m < mounts.GetCount(); ++m)
        {
            const MountRecord *rec = mounts.Get(m);

            if (nullptr == rec)
                continue;

            const AnsiString mk = MakeDirKey(ResolveDir(rec->entry.root));

            if (mk.Length() > skey.Length() && mk.StartsWith((skey + "/").c_str()))
            {
                item.nested_mount = true;
                item.note = "内含挂载「" + rec->entry.name + "」，需先解挂";
                break;
            }
        }

        if (item.inside_pack || item.nested_mount)
        {
            // 仍然列出（界面能看到原因），但建议名置空：不给一键登记
            item.suggested_name.Clear();
        }
        else
        {
            item.suggested_name = MakeUniqueName(item.suggested_name, taken);
            taken += item.suggested_name + AnsiString(",");
        }

        out.Create(item);

        if ((depth + 1) <= limit)
            ScanLevel(sub, depth + 1, limit, skip_hidden, out, taken);
    }
}

void PackManagerModel::ScanUnmanagedDirs(ManagedArray<UnmanagedDir> &out_dirs, bool skip_hidden,
                                         bool deep) const
{
    // 「未打包」只有一条判据：它不在任何已挂载包的目录下。
    // 包内子目录本来就归父包管，列出来只会诱导人再建一个重叠的包。
    const int limit = deep ? 2 : 1;

    AnsiString taken;

    CollectTakenNames(*this, taken);

    ScanLevel(workspace, 1, limit, skip_hidden, out_dirs, taken);
}

//── 资源管理器视图：目录树 + 文件列表（只读，不写盘）────────────────────

bool PackManagerModel::FetchManifest(const OSString &pack_root, AnsiString *out_error) const
{
    // 先看清单文件自己的 mtime：只枚举包根一层，代价恒定。
    // 用它（而不是内容）做缓存 key —— 工具写盘、人手编、git 切分支都会改 mtime。
    DirWalker probe(nullptr, false);

    ListLevel(pack_root, probe);

    if (mcache_valid && (mcache_.root == pack_root) &&
        (mcache_.manifest_mtime == probe.manifest_mtime))
        return true;

    AssetIndexTable next;
    AssetManifestInfo minfo;
    bool found = false;
    AnsiString err;

    if (!LoadPackManifest(pack_root, next, minfo, found, &err))
    {
        // 读失败就把旧缓存丢掉：宁可重读，也不要拿上一轮的结论糊弄界面
        mcache_valid = false;

        if (out_error)
            *out_error = err;

        return false;
    }

    mcache_.root           = pack_root;
    mcache_.root_text      = PathText(pack_root);
    mcache_.manifest_mtime = probe.manifest_mtime;
    mcache_.has_manifest   = found;

    mcache_.table.Clear();
    mcache_.table.CopyFrom(next);

    mcache_.all.Clear();

    if (found)
        mcache_.table.GetAllEntries(mcache_.all);

    mcache_valid = true;

    return true;
}

void PackManagerModel::InvalidateManifestCache() const
{
    mcache_valid = false;

    mcache_.table.Clear();
    mcache_.all.Clear();
    mcache_.root.Clear();
    mcache_.root_text.Clear();
    mcache_.manifest_mtime = 0;
    mcache_.has_manifest   = false;
}

void PackManagerModel::ClassifyFile(const ManifestCache &mc, const AnsiString &rel,
                                    int64 size, int64 mtime, PackFileItem &out) const
{
    out.rel   = rel;
    out.size  = size;
    out.mtime = mtime;
    out.mark  = PFM_NotAsset;

    AssetType type    = AssetType::Unknown;
    U8String  logical;

    // 判据直接用引擎自己的 DeriveLogical：它说不算资产，清单里就永远不该有它，
    // 标灰而不是标橙——否则 `README.md`、`thumbs.db` 全会被当成「漏提交」。
    if (!DeriveLogical(ToU8(rel), AssetType::Unknown, type, logical))
        return;

    out.logical = Narrow(logical);
    out.type    = AnsiString(GetAssetTypeName(type));

    // 没有清单时「未收录」是事实，但别去查一张空表
    if (!mc.has_manifest)
    {
        out.mark = PFM_Unlisted;
        return;
    }

    AssetIndexEntry e;

    if (!mc.table.FindByPath(type, logical, e))
    {
        out.mark = PFM_Unlisted;
        return;
    }

    e.id.ToString(out.id);
    out.hash = e.content_hash;

    // 与 DiffPackTables 的 meta_changed 同一条判据（size 或 mtime 不符）。
    // 这里刻意不算内容哈希：算的话每换一个目录就要把整支文件读一遍。
    out.mark = ((int64(e.size) != size) || (int64(e.mtime) != mtime)) ? PFM_Changed
                                                                     : PFM_Listed;
}

void PackManagerModel::FillDirStat(const ManifestCache &mc, const OSString &dir,
                                   AnsiString &rel, int depth,
                                   PackDirStat &out, const bool *stop) const
{
    if (depth < 0)
        return;

    DirWalker walker(nullptr, false);

    ManagedArray<DirWalker::SeenFile> fs;

    walker.files = &fs;

    ListLevel(dir, walker);

    for (int i = 0; i < fs.GetCount(); ++i)
    {
        if (stop && *stop)
            return;

        const DirWalker::SeenFile *sf = fs[i];

        if (!sf)
            continue;

        AnsiString sub = rel;

        if (!sub.IsEmpty())
            sub += "/";

        sub += Narrow(filesystem::GetLastPathComponent(sf->full));

        PackFileItem item;

        ClassifyFile(mc, sub, sf->size, sf->mtime, item);

        ++out.files;

        if (PFM_NotAsset == item.mark)
            continue;

        ++out.assets;

        switch (item.mark)
        {
        case PFM_Listed:   ++out.listed;   break;
        case PFM_Changed:  ++out.changed;  break;
        case PFM_Unlisted: ++out.unlisted; break;
        default: break;
        }
    }

    // 徽章不统计 Missing：那要对清单里每条做一次 FileExist，而清单条目是整包的，
    // 与这个子目录并无对应关系。人真要看红行，点开该目录由 ListDirectory 给全。
    if (depth <= 1)
        return;

    ManagedArray<OSString> subs;

    CollectSubdirs(dir, subs, true);

    for (int i = 0; i < subs.GetCount(); ++i)
    {
        if (stop && *stop)
            return;

        const OSString *sub = subs[i];

        if (!sub)
            continue;

        ++out.dirs;

        AnsiString child = rel;

        if (!child.IsEmpty())
            child += "/";

        child += Narrow(filesystem::GetLastPathComponent(*sub));

        FillDirStat(mc, *sub, child, depth - 1, out, stop);
    }
}

bool PackManagerModel::ListDirectory(const OSString &pack_root, const OSString &dir,
                                     ManagedArray<PackDirItem> &out_dirs,
                                     ManagedArray<PackFileItem> &out_files,
                                     int sub_depth, bool recursive,
                                     AnsiString *out_error, const bool *stop) const
{
    out_dirs.Clear();
    out_files.Clear();

    if (pack_root.IsEmpty() || dir.IsEmpty())
    {
        if (out_error)
            *out_error = "包根与目录都不能为空";

        return false;
    }

    if (!filesystem::IsDirectory(pack_root.c_str()))
    {
        if (out_error)
            *out_error = "资源包目录不存在：" + Narrow(pack_root);

        return false;
    }

    if (!filesystem::IsDirectory(dir.c_str()))
    {
        if (out_error)
            *out_error = "目录不存在：" + Narrow(dir);

        return false;
    }

    AnsiString err;

    if (!FetchManifest(pack_root, &err))
    {
        if (out_error)
            *out_error = err;

        return false;
    }

    const ManifestCache &mc = mcache_;
    const AnsiString root_text = mc.root_text;
    const AnsiString dir_text  = PathText(dir);

    // 目录必须在包根之下，否则「相对路径」没有意义，清单也对不上
    if ((dir_text.Length() != root_text.Length()) &&
        !dir_text.StartsWithIgnoreCase(root_text.c_str()))
    {
        if (out_error)
            *out_error = "目录不在该资源包内：" + dir_text;

        return false;
    }

    AnsiString dir_rel;

    if (dir_text.Length() > root_text.Length())
    {
        // 跳过分隔符：root 结尾不带 '/'，dir 的下一段从前缀后第一个字符开始
        dir_rel = dir_text.SubString(root_text.Length() + 1,
                                     dir_text.Length() - root_text.Length() - 1);
    }

    //── 子目录（树的一层）──
    ManagedArray<OSString> subs;

    CollectSubdirs(dir, subs, true);

    for (int i = 0; i < subs.GetCount(); ++i)
    {
        if (stop && *stop)
            break;

        const OSString *sub = subs[i];

        if (!sub)
            continue;

        PackDirItem item;

        item.name = Narrow(filesystem::GetLastPathComponent(*sub));
        item.rel  = dir_rel.IsEmpty() ? item.name : (dir_rel + AnsiString("/") + item.name);

        if (sub_depth != 0)
            FillDirStat(mc, *sub, item.rel, sub_depth, item.stat, stop);

        out_dirs.Create(item);
    }

    //── 文件 ──
    DirWalker walker(nullptr, false);

    ManagedArray<DirWalker::SeenFile> fs;

    walker.files = &fs;

    if (recursive)
        StatDir(dir, walker);
    else
        ListLevel(dir, walker);

    for (int i = 0; i < fs.GetCount(); ++i)
    {
        if (stop && *stop)
            break;

        const DirWalker::SeenFile *sf = fs[i];

        if (!sf)
            continue;

        // 递归时 fullname 带上了 dir 以下的整段，按前缀削掉；单层时直接取文件名
        const AnsiString ftext = PathText(sf->full);

        AnsiString tail;

        if ((ftext.Length() > dir_text.Length()) &&
            ftext.StartsWithIgnoreCase(dir_text.c_str()) &&
            (ftext[dir_text.Length()] == '/'))
            tail = ftext.SubString(dir_text.Length() + 1, ftext.Length() - dir_text.Length() - 1);
        else
            tail = Narrow(filesystem::GetLastPathComponent(sf->full));

        const AnsiString rel = dir_rel.IsEmpty() ? tail : (dir_rel + AnsiString("/") + tail);

        PackFileItem item;

        ClassifyFile(mc, rel, sf->size, sf->mtime, item);

        // 列表显示的是「文件名叫什么」，递归时 tail 带子路径，取末段
        item.name = Narrow(filesystem::GetLastPathComponent(sf->full));

        out_files.Create(item);
    }

    //── 清单里有、盘上没有的行（红）：只能从清单侧反查 ──
    for (int i = 0; i < mc.all.GetCount(); ++i)
    {
        if (stop && *stop)
            break;

        const AssetIndexEntry *e = mc.all[i];

        if (!e)
            continue;

        const OSString  phy    = ToOSString(e->physical_path);
        const AnsiString erel  = Narrow(phy);
        const AnsiString ed    = DirPart(erel);

        if (recursive ? !SameOrUnder(ed, dir_rel) : !EqualFold(ed, dir_rel.c_str()))
            continue;

        if (filesystem::FileExist(filesystem::JoinPathWithFilename(pack_root, phy)))
            continue;

        PackFileItem item;

        item.name    = Narrow(filesystem::GetLastPathComponent(phy));
        item.rel     = erel;
        item.logical = Narrow(e->logical_path);
        item.type    = AnsiString(GetAssetTypeName(e->type));
        item.mark    = PFM_Missing;

        e->id.ToString(item.id);
        item.hash  = e->content_hash;
        item.size  = int64(e->size);
        item.mtime = int64(e->mtime);

        out_files.Create(item);
    }

    return true;
}

bool PackManagerModel::AddPack(const OSString &dir, const AnsiString &name,
                               IPackObserver *observer, AnsiString *out_error)
{
    (void)observer;

    // 新包可能自带清单，也可能随后被写出来：缓存必须重来
    InvalidateManifestCache();

    if (out_error)
        out_error->Clear();

    if (dir.IsEmpty())
    {
        if (out_error)
            *out_error = "empty directory";

        return false;
    }

    if (!filesystem::IsDirectory(dir.c_str()))
    {
        if (out_error)
            *out_error = "directory not found: " + Narrow(dir);

        return false;
    }

    if (IsReservedMountName(name))
    {
        // apk / ext / data 由平台后端占用，写进挂载表只会让人以为能覆盖它
        if (out_error)
            *out_error = "reserved mount name: " + name;

        return false;
    }

    if (nullptr != mounts.Find(name))
    {
        if (out_error)
            *out_error = "mount name already exists: " + name;

        return false;
    }

    if (FindPackByDir(dir) >= 0)
    {
        if (out_error)
            *out_error = "directory already managed: " + Narrow(dir);

        return false;
    }

    MountEntry entry;

    entry.name = name;

    // 通过管理器登记的包默认是可写的：这个工具的本职就是往里写清单。
    // MountEntry 的默认值是只读（引擎侧的保守语义），若沿用会让「一键更新」
    // 在刚登记的包上直接报 "mount is read-only"。要保护某个包就在界面勾「只读」。
    entry.only_read = false;

    // 表里存相对路径（相对工作区根），换机器不用改表；工作区外的只能存绝对路径。
    // 比较用折叠大小写的 key，落盘的文本用保留大小写的 PathText。
    const AnsiString dkey  = MakeDirKey(dir);
    const AnsiString wkey  = MakeDirKey(workspace);
    const AnsiString dtext = PathText(dir);
    const AnsiString wtext = PathText(workspace);

    // root 是 OSString（平台路径），PathText 给的是 UTF-8 的 AnsiString，过一道转换。
    if ((dtext.Length() > (wtext.Length() + 1)) && dkey.StartsWith((wkey + "/").c_str()))
        entry.root = ToOSString(dtext.SubString(wtext.Length() + 1).c_str());
    else
        entry.root = ToOSString(dtext.c_str());

    if (!mounts.Add(entry, out_error))
        return false;

    RebuildFromMounts();

    // 当场 stat 一次：新登记的包若等到 Refresh 才统计，调用方（界面/测试）拿到的
    // 全是 0，看起来像「扫描坏了」。这里只多走一遍目录，不算哈希，代价可接受。
    const int fresh = FindPackByName(name);

    if (fresh >= 0)
        StatPackDirectory(*packs[fresh], algo);

    GLogInfo(u8"已登记资源包「%s」→ %s（尚未落盘）", name.c_str(), Narrow(entry.root).c_str());

    return true;
}

bool PackManagerModel::UpdateMount(int index, const MountEntry &entry, AnsiString *out_error)
{
    InvalidateManifestCache();

    if (out_error)
        out_error->Clear();

    const MountRecord *rec = mounts.Get(index);

    if (nullptr == rec)
    {
        if (out_error)
            *out_error = "bad mount index";

        return false;
    }

    if (!mounts.Modify(rec->entry.name, entry, out_error))
        return false;

    RebuildFromMounts();

    return true;
}

bool PackManagerModel::RemoveMount(int index, AnsiString *out_error)
{
    InvalidateManifestCache();

    if (out_error)
        out_error->Clear();

    const MountRecord *rec = mounts.Get(index);

    if (nullptr == rec)
    {
        if (out_error)
            *out_error = "bad mount index";

        return false;
    }

    // 只从挂载表里去掉条目，绝不删目录：删错一个 res 是不可恢复的。
    if (!mounts.Remove(rec->entry.name))
    {
        if (out_error)
            *out_error = "remove failed: " + rec->entry.name;

        return false;
    }

    RebuildFromMounts();

    return true;
}

bool PackManagerModel::SaveMounts(AnsiString *out_error)
{
    if (out_error)
        out_error->Clear();

    if (mounts.GetPath().IsEmpty())
    {
        if (mount_path.IsEmpty())
        {
            if (out_error)
                *out_error = "mount table path not set";

            return false;
        }
    }

    return mounts.Save(out_error);
}

bool PackManagerModel::IsMountDirty() const
{
    return mounts.IsDirty();
}

void PackManagerModel::BuildStatusLine(AnsiString &out_line) const
{
    int managed = 0;
    int dirty   = 0;
    int missing = 0;
    int indexed = 0;

    for (int i = 0; i < packs.GetCount(); ++i)
    {
        const PackInfo *info = packs[i];

        if (nullptr == info)
            continue;

        if (info->IsManaged())
            ++managed;

        if (!info->dir_exists)
            ++missing;

        if (info->indexed)
            ++indexed;

        if (!info->IsClean())
            ++dirty;
    }

    out_line = AnsiString("包 ") + AnsiString::numberOf(managed)
             + AnsiString("，已挂载 ") + AnsiString::numberOf(indexed);

    if (dirty > 0)
        out_line += AnsiString("，待更新 ") + AnsiString::numberOf(dirty);

    if (missing > 0)
        out_line += AnsiString("，缺目录 ") + AnsiString::numberOf(missing);

    if (mounts.IsDirty())
        out_line += AnsiString("，挂载表未保存");

    out_line += AnsiString("，算法 ") + algo;
}

const char *PackInfo::StateText() const
{
    if (!dir_exists)            return "缺目录";
    if (!IsManaged())           return "未登记";
    if (!has_manifest)          return "无清单";
    if (algo_stale)             return "算法不一致";
    if (!diff.IsClean())        return "有差异";
    if (newer_than_manifest)    return "疑似有改动";
    if (!indexed)               return "未挂载";
    if (locked)                 return "条目锁定";

    return "正常";
}

}//namespace tools
}//namespace asset
}//namespace hgl
