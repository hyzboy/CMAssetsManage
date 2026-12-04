// TestPackManagerModel.cpp —— 资源包工具内核（Qt-free）的契约判据。
//
// 这一层是 GUI 与 CLI 共用的业务规则，它错了两个前端会一起错，所以必须在
// 不启动 Qt 的前提下被 ctest 覆盖到。锁定的判据：
//   1. MountTable —— asset_mount.toml 的保注释往返、脏标记起止、保留名与条目校验；
//   2. PackManagerModel —— 目录归一化（同一目录的不同写法只能登记一次）、
//      登记 → 落盘 → 重载 的闭环；
//   3. 未打包目录扫描 —— 包内子目录的归属判定、建议名避重；
//   4. 检查语义 —— check_only 绝不写盘、改名按内容哈希配对、更新后归零。
//
// 这里的「资源包」指已挂载的资源目录（见 doc/Pack.md「资源包 ≠ APK」），与 APK 打包无关。
#include "MountTable.h"
#include "ManifestOps.h"
#include "PackManagerModel.h"

#include <hgl/asset/AssetManifest.h>
#include <hgl/asset/AssetSource.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Filename.h>
#include <hgl/filesystem/EnumFile.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::asset;
using namespace hgl::asset::tools;

namespace
{
    int g_fail = 0;
    int g_pass = 0;

    const OSString kWorkspace = OS_TEXT("pmm_tmp");

    void Check(bool cond, const char *what, const AnsiString &detail = AnsiString())
    {
        if (cond)
        {
            ++g_pass;
            return;
        }

        ++g_fail;
        GLogError("失败：%s %s", what, detail.c_str());
    }

    /// AnsiString 与字面量比较统一走对象，免得依赖 const char* 重载。
    bool Eq(const AnsiString &a, const char *b)
    {
        return a == AnsiString(b);
    }

    AnsiString Narrow(const OSString &str)
    {
        const U8String u8_str = ToU8String(str);

        return AnsiString(reinterpret_cast<const char *>(u8_str.c_str()), u8_str.Length());
    }

    bool Contains(const AnsiString &text, const char *needle)
    {
        return text.FindString(AnsiString(needle), 0) >= 0;
    }

    OSString Join(const OSString &base, const char *leaf)
    {
        return filesystem::JoinPathWithFilename(base, ToOSString(leaf));
    }

    /// filesystem::MakePath 只认平台分隔符、只逐级创建「以分隔符结尾」的路径，
    /// 传 "a\b" 这种不带尾部分隔符的串只会建出 a。测试里路径是手写的混合分隔符，
    /// 所以先按两种分隔符切开、再用反斜杠逐级累积重建。
    bool MakeDirs(const OSString &path)
    {
        if (path.IsEmpty())
            return false;

        const AnsiString narrow = Narrow(path);

        OSString acc;
        int start = 0;

        if ((narrow.Length() >= 3) && (narrow[1] == ':'))
        {
            acc = ToOSString(narrow.SubString(0, 3).c_str());    // 形如 "E:\"
            start = 3;
        }

        for (int i = start; i <= narrow.Length(); ++i)
        {
            const bool cut = (i == narrow.Length()) || ('/' == narrow[i]) || ('\\' == narrow[i]);

            if (!cut)
                continue;

            const AnsiString piece = narrow.SubString(start, i - start);

            if (piece.Length() > 0)
            {
                // 相对路径的第一级：acc 还是空的，JoinPathWithFilename 给不出结果
                acc = acc.IsEmpty() ? ToOSString(piece.c_str())
                                    : filesystem::JoinPathWithFilename(acc, ToOSString(piece.c_str()));

                filesystem::MakePath(acc + OS_TEXT("\\"));
            }

            start = i + 1;
        }

        return filesystem::IsDirectory(path.c_str());
    }

    bool WriteText(const OSString &path, const AnsiString &text)
    {
        const OSString parent = filesystem::GetParentPath(path);

        if (!parent.IsEmpty() && !MakeDirs(parent))
            return false;

        return filesystem::SaveMemoryToFile(path, text.c_str(), text.Length()) == text.Length();
    }

    void RemoveTree(const OSString &path);

    /// Windows 上 filesystem::DeleteTree 只有声明没有实现，DeletePath 又是单层删除，
    /// 所以照 TestAssetPack 的做法用 EnumFile 自底向上清空。
    class TreeRemover : public filesystem::EnumFile
    {
    protected:

        filesystem::EnumFileConfig *CreateSubConfig(filesystem::EnumFileConfig *up_efc,
                                                   const filesystem::FileInfo &fi) override
        {
            RemoveTree(filesystem::JoinPathWithFilename(up_efc->folder_name, fi.name));

            return nullptr;
        }

        void ProcFile(filesystem::EnumFileConfig *cfg, filesystem::FileInfo &fi) override
        {
            filesystem::FileDelete(filesystem::JoinPathWithFilename(cfg->folder_name, fi.name));
        }
    };

    void RemoveTree(const OSString &path)
    {
        if (path.IsEmpty() || !filesystem::IsDirectory(path.c_str()))
            return;

        TreeRemover remover;

        filesystem::EnumFileConfig config(path);

        config.proc_folder = true;
        config.proc_file   = true;
        config.sub_folder  = true;

        remover.Enum(&config);

        filesystem::DeletePath(path);
    }

    /// 造一个像样的工作区：两个包候选目录 + 一个非资产目录 + 一对同名兄弟目录。
    void MakeWorkspace()
    {
        RemoveTree(kWorkspace);

        if (!filesystem::MakePath(kWorkspace))
        {
            GLogError("无法创建临时工作区");
            ++g_fail;
            return;
        }

        // 建不出来就直接算失败，否则后面整组断言都是假报错。
        // 后缀必须是引擎认得的资产命名（`.geo.toml` 之类），否则根本进不了索引 —— 见 DeriveLogical。
        Check(WriteText(Join(kWorkspace, "res/hero.geo.toml"), "MESH-ALPHA"), "写入 res/hero.geo.toml");
        Check(WriteText(Join(kWorkspace, "res/deep/unit.geo.toml"), "MESH-BETA"), "写入 res/deep/unit.geo.toml");
        Check(WriteText(Join(kWorkspace, "ShaderLibrary/simple.hlsl"), "float4 f();"), "写入 ShaderLibrary");
        Check(WriteText(Join(kWorkspace, "ShaderLibrary/simple.geo.toml"), "SHADER-SIMPLE"),
              "写入 ShaderLibrary/simple.geo.toml");
        Check(WriteText(Join(kWorkspace, "notes/readme.txt"), "not an asset"), "写入 notes");
        Check(WriteText(Join(kWorkspace, "left/deep/x.txt"), "X"), "写入 left/deep");
        Check(WriteText(Join(kWorkspace, "right/deep/y.txt"), "Y"), "写入 right/deep");
    }

    OSString MountPath()
    {
        return Join(kWorkspace, "asset_mount.toml");
    }

    int IndexOf(const PackManagerModel &model, const char *name)
    {
        for (int i = 0; i < model.GetPackCount(); ++i)
        {
            const PackInfo *info = model.GetPack(i);

            if (nullptr != info && info->name == AnsiString(name))
                return i;
        }

        return -1;
    }

    // ── 1. MountTable 保注释往返 ─────────────────────────────────────────

    const char *kSampleText =
        "# 资产挂载表\n"
        "# 字段：name / root / build_index / load_manifest / save_manifest / only_read\n"
        "\n"
        "[[mount]]\n"
        "name = \"res\"\n"
        "root = \"res\"\n"
        "load_manifest = false   # 这批资源没有清单，跳过读取\n"
        "\n"
        "[[mount]]\n"
        "name = \"shader\"\n"
        "root = \"ShaderLibrary\"\n"
        "only_read = true\n"
        "future_key = 7\n";

    void TestMountTableRoundTrip()
    {
        MakeWorkspace();

        GLogInfo("── MountTable 保注释往返 ──");

        MountTable table;
        AnsiString error;

        Check(table.LoadFromText(MountPath(), AnsiString(kSampleText), &error),
              "解析挂载表", error);
        Check(table.IsRewritable(), "判定为可安全重写", table.GetNote());
        Check(table.GetCount() == 2, "两条挂载记录");
        Check(!table.IsDirty(), "刚读入时不脏");

        const MountRecord *rec = table.Find(AnsiString("res"));

        Check(nullptr != rec, "按名找到 res");

        if (nullptr != rec)
        {
            Check(Narrow(rec->entry.root) == AnsiString("res"), "root 原样保留");
            Check(!rec->entry.load_manifest, "显式 false 被读到");
            Check(rec->entry.build_index, "缺省字段取默认值 true");
            Check(rec->entry.only_read, "only_read 默认只读");
        }

        // 改语义值 → 变脏；重写时要保住头注释、块内注释与未知键。
        MountEntry edit;

        if (nullptr != rec)
            edit = rec->entry;

        edit.save_manifest = true;

        Check(table.Modify(AnsiString("res"), edit, &error), "改写 res", error);
        Check(table.IsDirty(), "改写后变脏");

        AnsiString text;

        Check(table.BuildText(text), "生成文本", table.GetNote());
        Check(Contains(text, "future_key"), "未知键未被抹掉");
        Check(Contains(text, "save_manifest"), "新字段已写入");
        Check(Contains(text, "shader"), "未改动的条目仍在");

        Check(table.Save(&error), "落盘", error);
        Check(filesystem::FileExist(MountPath()), "配置文件已生成");

        MountTable again;

        Check(again.Load(MountPath(), &error), "重新读入", error);
        Check(again.GetCount() == 2, "条目数不变");
        Check(!again.IsDirty(), "落盘后脏标记复位");

        const MountRecord *res2 = again.Find(AnsiString("res"));

        Check(nullptr != res2 && res2->entry.save_manifest, "改过的值被持久化");
        Check(nullptr != res2 && !res2->entry.load_manifest, "另一个显式 false 也还在");

        // 同名追加必须失败，且不能把已有条目挤掉。
        MountEntry dup;

        dup.name = "res";
        dup.root = OS_TEXT("elsewhere");

        Check(!again.Add(dup, &error), "同名条目被拒", error);
        Check(again.GetCount() == 2, "拒绝后条目数未变");

        Check(again.Remove(AnsiString("shader")), "删除条目");
        Check(again.IsDirty(), "删除也算改动");

        AnsiString after;

        Check(again.BuildText(after), "删除后仍可生成");
        Check(!Contains(after, "future_key"), "被删条目的整块一起消失");

        // 注释保真里最关键的一条：块内注释跟着条目走。
        Check(Contains(after, "这批资源没有清单"), "保留条目的块内注释未丢");
    }

    void TestMountTableGuards()
    {
        MakeWorkspace();

        GLogInfo("── 保留名与条目校验 ──");

        Check(MountTable::IsReservedName(AnsiString("apk")),  "apk 是保留名");
        Check(MountTable::IsReservedName(AnsiString("ext")),  "ext 是保留名");
        Check(MountTable::IsReservedName(AnsiString("data")), "data 是保留名");
        Check(!MountTable::IsReservedName(AnsiString("res")), "res 不是保留名");

        MountTable table;
        AnsiString error;

        table.ResetNew();

        Check(table.IsRewritable(), "新建表可写");
        Check(table.GetCount() == 0, "新建表为空");

        // 头注释里本来就拿 [[mount]] 举例，判据要落在「没有真的条目体」上。
        AnsiString fresh;

        Check(table.BuildText(fresh), "新建表可生成文本", table.GetNote());
        Check(Contains(fresh, "资产包裹挂载配置"), "带标准头注释");
        Check(!Contains(fresh, "name ="), "空表不落条目体");

        MountEntry bad;

        Check(!MountTable::Validate(bad, &table, error), "空条目被拒", error);

        bad.name = "res";
        Check(!MountTable::Validate(bad, &table, error), "空 root 被拒", error);

        bad.root = OS_TEXT("res");
        Check(MountTable::Validate(bad, &table, error), "最小合法条目", error);

        bad.name = "apk";
        Check(!MountTable::Validate(bad, &table, error), "保留名被拒", error);

        bad.name = "bad name";
        Check(!MountTable::Validate(bad, &table, error), "含空格的名字被拒", error);

        bad.name = "a/b";
        Check(!MountTable::Validate(bad, &table, error), "含分隔符的名字被拒", error);

        bad.name = "res";
        Check(MountTable::Validate(bad, &table, error), "与自身比较不误判重名");

        Check(table.Add(bad, &error), "加入 res", error);

        MountEntry other;

        other.name = "res";
        other.root = OS_TEXT("other");

        Check(!MountTable::Validate(other, &table, error), "重名被拒", error);
        Check(table.GetCount() == 1, "重名条目未混入");
    }

    // ── 2. 模型：登记 → 落盘 → 重载 ──────────────────────────────────────

    void TestModelLifecycle()
    {
        MakeWorkspace();

        GLogInfo("── 模型：登记 / 检查 / 更新 / 落盘 ──");

        PackManagerModel model;
        AnsiString error;

        // 配置文件还不存在：不该算失败，表留空即可。
        Check(model.Init(kWorkspace, MountPath(), &error), "初始化（无配置文件）", error);
        Check(model.GetPackCount() == 0, "初始没有包");
        Check(!model.IsMountDirty(), "初始不脏");

        const OSString res = Join(kWorkspace, "res");

        Check(model.AddPack(res, "res", nullptr, &error), "登记 res", error);
        Check(model.IsMountDirty(), "登记后未落盘 → 脏");
        Check(model.GetPackCount() == 1, "包数 +1");
        Check(!filesystem::FileExist(MountPath()), "AddPack 本身不碰磁盘");

        const int idx = IndexOf(model, "res");

        Check(idx >= 0, "能按名字找到 res");

        const PackInfo *info = model.GetPack(idx);

        const AnsiString diag = nullptr != info
            ? (Narrow(info->dir) + " count=" + AnsiString::numberOf((int)info->file_count)
               + " ro=" + AnsiString::numberOf(info->only_read ? 1 : 0)
               + " man=" + AnsiString::numberOf(info->has_manifest ? 1 : 0))
            : AnsiString("no PackInfo");

        Check(nullptr != info && info->dir_exists, "目录存在被识别", diag);
        Check(nullptr != info && info->file_count == 2, "只 stat 就算到两个文件", diag);
        Check(nullptr != info && !info->has_manifest, "还没有清单");
        Check(nullptr != info && nullptr != info->StateText(), "状态文案可用");

        // 同一目录换一种分隔符写法，仍然只能登记一次：目录 key 已归一化。
        const OSString alt = kWorkspace + OS_TEXT("/res");

        Check(!model.AddPack(alt, "res2", nullptr, &error), "同目录重复登记被拒", error);
        Check(model.GetPackCount() == 1, "拒绝后包数不变");

        // 平台保留名不能被登记成包。
        Check(!model.AddPack(Join(kWorkspace, "ShaderLibrary"), "data", nullptr, &error),
              "保留名被拒", error);

        Check(model.AddPack(Join(kWorkspace, "ShaderLibrary"), "shader", nullptr, &error),
              "登记 shader", error);

        // 检查：check_only 绝不写盘。
        Check(model.CheckPack(idx, nullptr, &error), "检查 res", error);

        const PackInfo *checked = model.GetPack(idx);

        Check(nullptr != checked && checked->diff.added >= 2, "无清单时目录里的文件都算新增",
              checked ? checked->diff.FormatOneLine() : AnsiString());
        Check(!filesystem::FileExist(GetAssetManifestPath(res)), "检查没有写出清单");

        // 更新：写清单，再检查就干净了。
        Check(model.ApplyPack(idx, false, nullptr, &error), "更新 res", error);

        const PackInfo *applied = model.GetPack(idx);

        Check(filesystem::FileExist(GetAssetManifestPath(res)), "清单已生成");
        Check(nullptr != applied && applied->has_manifest, "统计里也认到清单");

        Check(model.CheckPack(idx, nullptr, &error), "更新后再检查", error);

        const PackInfo *clean = model.GetPack(idx);

        Check(nullptr != clean && clean->diff.IsClean(), "更新后无差异",
              clean ? clean->diff.FormatOneLine() : AnsiString());

        // 改一条语义值 → 又变脏。
        const MountRecord *rec = model.GetMounts().Find(AnsiString("res"));

        Check(nullptr != rec, "挂载表里能查到 res");

        if (nullptr != rec)
        {
            MountEntry edit = rec->entry;

            edit.only_read = false;

            Check(model.UpdateMount(idx, edit, &error), "改写挂载项", error);
            Check(model.IsMountDirty(), "改写后变脏");
        }

        // 落盘 → 新模型重载 → 状态一致。
        Check(model.SaveMounts(&error), "挂载表落盘", error);
        Check(!model.IsMountDirty(), "落盘后不脏");
        Check(filesystem::FileExist(MountPath()), "配置文件已生成");

        AnsiString saved;

        {
            MountTable probe;

            Check(probe.Load(MountPath(), &error), "读回落盘的表", error);

            const MountRecord *pr = probe.Find(AnsiString("res"));

            Check(nullptr != pr && !pr->entry.only_read, "only_read=false 被持久化");
        }

        PackManagerModel reloaded;

        Check(reloaded.Init(kWorkspace, MountPath(), &error), "重载初始化", error);
        Check(reloaded.GetPackCount() == 2, "两个包都被读回");
        Check(IndexOf(reloaded, "res") >= 0, "res 回来了");
        Check(IndexOf(reloaded, "shader") >= 0, "shader 回来了");
        Check(!reloaded.IsMountDirty(), "重载后不脏");

        // Init 只重建挂载关系，不做全量统计（统计在 Refresh 里），先刷一次再验状态。
        reloaded.Refresh();

        const PackInfo *rl = reloaded.GetPack(IndexOf(reloaded, "res"));

        Check(nullptr != rl && rl->dir_exists, "重载后目录仍然可用");
        Check(nullptr != rl && rl->has_manifest, "重载后清单被认到");

        // 解挂一条 → 落盘 → 再重载。
        Check(reloaded.RemoveMount(IndexOf(reloaded, "shader"), &error), "解挂 shader", error);
        Check(reloaded.IsMountDirty(), "解挂后脏");
        Check(reloaded.SaveMounts(&error), "解挂落盘", error);

        PackManagerModel final_model;

        Check(final_model.Init(kWorkspace, MountPath(), &error), "三次初始化", error);
        Check(final_model.GetPackCount() == 1, "只剩一个包");

        AnsiString line;

        final_model.BuildStatusLine(line);
        Check(!line.IsEmpty(), "状态行可生成");
    }

    void TestRenameDetection()
    {
        MakeWorkspace();

        GLogInfo("── 改名识别 ──");

        PackManagerModel model;
        AnsiString error;

        Check(model.Init(kWorkspace, MountPath(), &error), "改名用例初始化", error);

        const OSString dir = Join(kWorkspace, "ShaderLibrary");

        Check(model.AddPack(dir, "shader", nullptr, &error), "登记 shader", error);

        const int idx = IndexOf(model, "shader");

        Check(model.ApplyPack(idx, false, nullptr, &error), "先生成清单", error);

        // 内容不变、只换名字：应识别成一次改名，而不是一增一删。
        Check(filesystem::FileRename(Join(dir, "fancy.geo.toml"), Join(dir, "simple.geo.toml")),
              "文件改名成功");

        Check(model.CheckPack(idx, nullptr, &error), "改名后检查", error);

        const PackInfo *info = model.GetPack(idx);

        Check(nullptr != info && info->diff.renamed == 1, "识别为一次改名",
              info ? info->diff.FormatOneLine() : AnsiString());
        Check(nullptr != info && info->diff.added == 0, "改名不当新增");
        Check(nullptr != info && info->diff.removed == 0, "改名不当删除");

        Check(model.ApplyPack(idx, false, nullptr, &error), "写回改名", error);
        Check(model.CheckPack(idx, nullptr, &error), "改名后再检查", error);

        const PackInfo *back = model.GetPack(idx);

        Check(nullptr != back && back->diff.IsClean(), "改名收敛干净",
              back ? back->diff.FormatOneLine() : AnsiString());
    }

    // ── 3. 未打包目录扫描 ────────────────────────────────────────────────

    const UnmanagedDir *FindRel(const ManagedArray<UnmanagedDir> &dirs, const char *rel)
    {
        for (int i = 0; i < dirs.GetCount(); ++i)
        {
            if (dirs[i]->rel == AnsiString(rel))
                return dirs[i];
        }

        return nullptr;
    }

    void TestUnmanagedScan()
    {
        MakeWorkspace();

        GLogInfo("── 未打包目录扫描 ──");

        PackManagerModel model;
        AnsiString error;

        Check(model.Init(kWorkspace, MountPath(), &error), "扫描用例初始化", error);
        Check(model.AddPack(Join(kWorkspace, "res"), "res", nullptr, &error), "挂上 res", error);

        ManagedArray<UnmanagedDir> shallow;

        model.ScanUnmanagedDirs(shallow, true, false);

        const UnmanagedDir *shader = FindRel(shallow, "ShaderLibrary");
        const UnmanagedDir *notes  = FindRel(shallow, "notes");

        Check(nullptr != shader, "列出未挂载的 ShaderLibrary");
        Check(nullptr != shader && !shader->inside_pack, "它不在任何包内");
        Check(nullptr != shader && shader->looks_asset, "按后缀认定像资产目录",
              nullptr != shader
                  ? (AnsiString("files=") + AnsiString::numberOf((int)shader->file_count)
                     + " dir=" + Narrow(shader->dir))
                  : AnsiString("nullptr"));
        Check(nullptr != shader && Eq(shader->suggested_name, "ShaderLibrary"), "建议名 = 目录名");

        Check(nullptr != notes, "也列出非资产目录（不猜用途）");
        Check(nullptr != notes && !notes->looks_asset, "notes 不像资产目录");

        Check(nullptr == FindRel(shallow, "res"), "已挂载目录不进「未打包」");
        Check(nullptr == FindRel(shallow, "res/deep"), "浅扫不进入已挂载包内部");

        ManagedArray<UnmanagedDir> deep;

        model.ScanUnmanagedDirs(deep, true, true);

        const UnmanagedDir *sub   = FindRel(deep, "res/deep");
        const UnmanagedDir *left  = FindRel(deep, "left/deep");
        const UnmanagedDir *right = FindRel(deep, "right/deep");

        Check(nullptr != sub, "深扫能看到包内子目录");
        Check(nullptr != sub && sub->inside_pack, "包内子目录被标注归属");
        Check(nullptr != sub && sub->suggested_name.IsEmpty(), "包内子目录不给建议名");

        // 同名兄弟目录：建议名必须自动避重，否则批量登记会撞名。
        Check(nullptr != left && nullptr != right, "两个同名子目录都被列出");

        if (nullptr != left && nullptr != right)
        {
            const bool ok_a = Eq(left->suggested_name, "deep")  && Eq(right->suggested_name, "deep_2");
            const bool ok_b = Eq(left->suggested_name, "deep_2") && Eq(right->suggested_name, "deep");

            Check(ok_a || ok_b, "同名目录的建议名自动加后缀避重",
                  left->suggested_name + AnsiString(" / ") + right->suggested_name);
        }

        // 隐藏目录被跳过：造一个 .hidden 目录再扫一次。
        WriteText(Join(kWorkspace, ".hidden/keep.png"), "PNG");

        ManagedArray<UnmanagedDir> hide;

        model.ScanUnmanagedDirs(hide, true, false);

        bool found_hidden = false;

        for (int i = 0; i < hide.GetCount(); ++i)
        {
            if (hide[i]->rel.StartsWith(AnsiString(".")))
                found_hidden = true;
        }

        Check(!found_hidden, "跳过隐藏目录");
    }

    // ── 4. 观察者回调与失败路径 ──────────────────────────────────────────

    class Recorder : public IPackObserver
    {
    public:

        int  progress = 0;
        int  diffs    = 0;
        bool saw_kind = false;

        void OnPackProgress(const PackProgress &p) override
        {
            if (!p.stage.IsEmpty())
                ++progress;
        }

        void OnPackDiff(const char *kind, const AssetIndexEntry &entry) override
        {
            if (nullptr != kind && kind[0] != '\0')
                saw_kind = true;

            (void)entry;

            ++diffs;
        }
    };

    void TestObserverAndFailures()
    {
        MakeWorkspace();

        GLogInfo("── 进度与差异回调 ──");

        PackManagerModel model;
        AnsiString error;

        Check(model.Init(kWorkspace, MountPath(), &error), "回调用例初始化", error);

        // 用一个「有资产、还没清单」的目录，才有差异可回报。
        Check(model.AddPack(Join(kWorkspace, "ShaderLibrary"), "shader", nullptr, &error),
              "登记 shader", error);

        Recorder rec;

        Check(model.CheckPack(IndexOf(model, "shader"), &rec, &error), "带观察者检查", error);
        Check(rec.progress > 0, "收到阶段回报");
        Check(rec.diffs > 0, "收到差异条目", AnsiString("diffs=") + AnsiString::numberOf(int(rec.diffs)));
        Check(rec.saw_kind, "差异带类别文本");

        // 越界下标与不存在的目录都必须带原因失败，而不是静默返回。
        Check(!model.CheckPack(model.GetPackCount(), nullptr, &error), "越界下标被拒", error);
        Check(!error.IsEmpty(), "越界下标有错误说明");

        Check(!model.AddPack(Join(kWorkspace, "no_such_dir"), "ghost", nullptr, &error),
              "不存在的目录被拒", error);
        Check(!error.IsEmpty(), "不存在的目录有错误说明");

        Check(1 == model.ApplyAll(false, nullptr, nullptr), "全部更新返回成功数");

        AnsiString line;

        model.BuildStatusLine(line);

        // 状态行是工具条上的紧凑文案：报的是计数与算法，不逐个列包名。
        Check(Contains(line, "包 1"), "状态行含包计数", line);
    }

    // ── 5. 资源管理器视图：ListDirectory 的清单状态与目录徽章 ──────────────

    const PackFileItem *FindFile(const ManagedArray<PackFileItem> &files, const char *rel)
    {
        for (int i = 0; i < files.GetCount(); ++i)
        {
            const PackFileItem *f = files[i];

            if (nullptr != f && f->rel == AnsiString(rel))
                return f;
        }

        return nullptr;
    }

    const PackDirItem *FindDir(const ManagedArray<PackDirItem> &dirs, const char *rel)
    {
        for (int i = 0; i < dirs.GetCount(); ++i)
        {
            const PackDirItem *d = dirs[i];

            if (nullptr != d && d->rel == AnsiString(rel))
                return d;
        }

        return nullptr;
    }

    void TestFileListMarks()
    {
        MakeWorkspace();

        GLogInfo("── 文件列表的清单状态 ──");

        PackManagerModel model;
        AnsiString error;

        Check(model.Init(kWorkspace, MountPath(), &error), "列表用例初始化", error);
        Check(model.AddPack(Join(kWorkspace, "res"), "res", nullptr, &error), "挂上 res", error);

        const OSString root = model.GetPack(IndexOf(model, "res"))->dir;

        ManagedArray<PackDirItem> dirs;
        ManagedArray<PackFileItem> files;

        // 刚登记的包还没有清单：颜色判据必须退化成「全都没收录」，而不是报错。
        Check(model.ListDirectory(root, root, dirs, files, 2, false, &error), "列包根", error);
        Check(files.GetCount() >= 1, "包根有文件行");

        const PackFileItem *hero = FindFile(files, "hero.geo.toml");

        Check(nullptr != hero, "列出 hero.geo.toml");
        Check(nullptr != hero && PFM_Unlisted == hero->mark, "无清单 ⇒ 未收录",
              nullptr != hero ? AnsiString::numberOf(hero->mark) : AnsiString("nullptr"));
        Check(nullptr != hero && Eq(hero->logical, "hero"), "逻辑路径已派生",
              nullptr != hero ? hero->logical : AnsiString());
        Check(nullptr != hero && !hero->type.IsEmpty(), "类型名非空");
        Check(nullptr == FindFile(files, "deep/unit.geo.toml"), "不递归就不该看到子目录文件");

        Check(nullptr != FindDir(dirs, "deep"), "子目录列成一个树节点");
        Check(nullptr == FindDir(dirs, "res"), "rel 相对包根，不重复包名");

        Check(model.ApplyPack(IndexOf(model, "res"), false, nullptr, &error), "写清单", error);

        Check(model.ListDirectory(root, root, dirs, files, 2, false, &error), "更新后再列", error);

        hero = FindFile(files, "hero.geo.toml");

        Check(nullptr != hero && PFM_Listed == hero->mark, "写盘后 ⇒ 已收录",
              nullptr != hero ? AnsiString::numberOf(hero->mark) : AnsiString("nullptr"));
        Check(nullptr != hero && !hero->id.IsEmpty(), "已收录的行带 AssetID");

        const PackDirItem *deep = FindDir(dirs, "deep");

        Check(nullptr != deep && 1 == deep->stat.assets, "徽章统计到子目录",
              nullptr != deep ? AnsiString::numberOf((int)deep->stat.assets) : AnsiString("nullptr"));
        Check(nullptr != deep && 1 == deep->stat.listed, "徽章里算作已收录");
        Check(nullptr != deep && 0 == deep->stat.missing, "徽章不填 missing（只在列表里给）");

        // 改内容：size 变了，不必算哈希也能判「该更新」
        Check(WriteText(Join(kWorkspace, "res/hero.geo.toml"), "MESH-ALPHA-MUCH-LONGER"),
              "改写 hero");

        Check(model.ListDirectory(root, root, dirs, files, 2, false, &error), "改动后再列", error);

        hero = FindFile(files, "hero.geo.toml");

        Check(nullptr != hero && PFM_Changed == hero->mark, "大小变了 ⇒ 待更新",
              nullptr != hero ? AnsiString::numberOf(hero->mark) : AnsiString("nullptr"));

        // 新增资产 + 新增非资产
        Check(WriteText(Join(kWorkspace, "res/new.geo.toml"), "MESH-GAMMA"), "写入 new");
        Check(WriteText(Join(kWorkspace, "res/readme.txt"), "plain text"), "写入 readme.txt");

        Check(model.ListDirectory(root, root, dirs, files, 2, false, &error), "增文件后再列", error);

        const PackFileItem *fresh = FindFile(files, "new.geo.toml");
        const PackFileItem *plain = FindFile(files, "readme.txt");
        const PackFileItem *list  = FindFile(files, ".asset_manifest.toml");

        Check(nullptr != fresh && PFM_Unlisted == fresh->mark, "新资产 ⇒ 未收录",
              nullptr != fresh ? AnsiString::numberOf(fresh->mark) : AnsiString("nullptr"));
        Check(nullptr != plain && PFM_NotAsset == plain->mark, "非资产 ⇒ 标灰",
              nullptr != plain ? AnsiString::numberOf(plain->mark) : AnsiString("nullptr"));
        Check(nullptr != list && PFM_NotAsset == list->mark, "清单文件自己也算非资产",
              nullptr != list ? AnsiString::numberOf(list->mark) : AnsiString("nullptr"));

        // 清单有、盘上无：只能从清单侧反查出来
        Check(filesystem::FileDelete(Join(kWorkspace, "res/deep/unit.geo.toml")), "删掉 unit");

        Check(model.ListDirectory(root, root, dirs, files, 2, true, &error), "递归列包根", error);

        const PackFileItem *gone = FindFile(files, "deep/unit.geo.toml");

        Check(nullptr != gone, "递归时能看到子目录里的文件");
        Check(nullptr != gone && PFM_Missing == gone->mark, "盘上没了 ⇒ 缺失行",
              nullptr != gone ? AnsiString::numberOf(gone->mark) : AnsiString("nullptr"));
        Check(nullptr != gone && Eq(gone->logical, "deep/unit"), "缺失行仍带逻辑路径",
              nullptr != gone ? gone->logical : AnsiString());

        // 关掉汇总：徽章应当整排为零，别偷偷做 IO
        dirs.Clear();
        files.Clear();

        Check(model.ListDirectory(root, root, dirs, files, 0, false, &error), "sub_depth=0", error);

        const PackDirItem *flat = FindDir(dirs, "deep");

        Check(nullptr != flat && 0 == flat->stat.files, "sub_depth=0 ⇒ 不统计",
              nullptr != flat ? AnsiString::numberOf((int)flat->stat.files) : AnsiString("nullptr"));

        // 缓存按包根分：换到另一个没清单的包，结论不能被上一个包污染
        Check(model.AddPack(Join(kWorkspace, "ShaderLibrary"), "shader", nullptr, &error),
              "挂上 shader", error);

        const OSString shader = model.GetPack(IndexOf(model, "shader"))->dir;

        dirs.Clear();
        files.Clear();

        Check(model.ListDirectory(shader, shader, dirs, files, 1, false, &error), "列 shader", error);

        const PackFileItem *geo  = FindFile(files, "simple.geo.toml");
        const PackFileItem *hlsl = FindFile(files, "simple.hlsl");

        Check(nullptr != geo && PFM_Unlisted == geo->mark, "新包自己没清单 ⇒ 未收录",
              nullptr != geo ? AnsiString::numberOf(geo->mark) : AnsiString("nullptr"));
        Check(nullptr != hlsl && PFM_NotAsset == hlsl->mark, "裸着色器源文件不算资产",
              nullptr != hlsl ? AnsiString::numberOf(hlsl->mark) : AnsiString("nullptr"));

        // 越界的目录：相对路径没有基准，必须报错而不是给一堆假结论
        dirs.Clear();
        files.Clear();

        Check(!model.ListDirectory(root, Join(kWorkspace, "notes"), dirs, files, 1, false, &error),
              "包外目录被拒", error);
        Check(!error.IsEmpty(), "包外目录有说明");
        Check(0 == files.GetCount(), "被拒时不留下半截结果");
    }

}//anonymous namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestPackManagerModel"));

    TestMountTableRoundTrip();
    TestMountTableGuards();
    TestModelLifecycle();
    TestRenameDetection();
    TestUnmanagedScan();
    TestObserverAndFailures();
    TestFileListMarks();

    RemoveTree(kWorkspace);

    if (g_fail != 0)
    {
        GLogError("=== TestPackManagerModel: %d 通过 / %d 失败 ===", g_pass, g_fail);
        return 1;
    }

    GLogInfo("=== TestPackManagerModel: %d 项全部通过 ===", g_pass);
    return 0;
}