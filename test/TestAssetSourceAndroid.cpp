// TestAssetSourceAndroid.cpp —— Android 资源包后端 + 位置透明 URI 的契约判据。
//
// 这个用例**在非 Android 平台上同样跑**：后端把「容器怎么取字节」抽成了
// AndroidBlobProvider，测试注入一个指向临时目录的假容器，于是 apk 段的全部逻辑
// （清单优先、现场扫描、越界拒绝、身份持久、保留名挂载）在桌面端就能回归。
//
// 锁定七件事：
//   1. `apk` / `ext` / `data` 三个保留段的解析、IsMounted()、ToString 往返；
//   2. 保留挂载名判定、名字表回环、挂载表名单枚举；
//   3. 无清单时的现场扫描：索引、Exists、Stat、Open、ListDirectory、只读语义、越界拒绝；
//   4. 有清单时清单决定身份（重挂载 ID 不变），且未登记文件只是没有身份、不是读不到；
//   5. 清单在场但损坏 ⇒ 挂载失败且不残留挂载项；容器不可枚举且无清单 ⇒ 挂载失败；
//   6. 后端持有 provider 的**副本**：卸载后端后全局 provider 依然可用；
//   7. 最终验收判据 —— 同一个 `geo:apk:` URI 经 OpenAssetStream 拿到正确字节。
#include <hgl/asset/AssetURI.h>
#include <hgl/asset/AssetSource.h>
#include <hgl/asset/AssetSourceAndroid.h>
#include <hgl/asset/AssetIndex.h>
#include <hgl/asset/AssetManifest.h>
#include <hgl/asset/AssetStream.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/EnumFile.h>
#include <hgl/io/InputStream.h>
#include <hgl/type/ValueArray.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::asset;

namespace
{
    int g_fail = 0;
    int g_pass = 0;

    U8String U8(const char *str)
    {
        return U8String(reinterpret_cast<const u8char *>(str));
    }

    OSString OS(const char *str)
    {
        return ToOSString(U8(str));
    }

    AnsiString Narrow(const OSString &str)
    {
        const U8String u8_str = ToU8String(str);
        return AnsiString(reinterpret_cast<const char *>(u8_str.c_str()), u8_str.Length());
    }

    void Check(bool cond, const char *what, const char *detail = "")
    {
        if (cond)
        {
            ++g_pass;
            return;
        }

        ++g_fail;
        GLogError(u8"失败：%s %s", what, detail);
    }

    void CheckText(const OSString &actual, const OSString &expect, const char *what)
    {
        if (actual == expect)
        {
            ++g_pass;
            return;
        }

        ++g_fail;
        GLogError(u8"失败：%s 实际=[%s] 期望=[%s]",
                  what, Narrow(actual).c_str(), Narrow(expect).c_str());
    }

    bool Contains(const AnsiString &text, const char *needle)
    {
        return text.FindString(AnsiString(needle), 0) >= 0;
    }

    /// 挂载表里是否有这个名字（顺带验证 B4 的名单枚举）
    bool IsMountedName(const char *name)
    {
        ManagedArray<AnsiString> names;
        GetAssetsSourceNames(names);

        for (int i = 0; i < names.GetCount(); ++i)
            if (names[i] != nullptr && *names[i] == AnsiString(name))
                return true;

        return false;
    }

    // ── 临时目录（filesystem::DeleteTree 在 Windows 上只有声明，沿用 TestAssetPack 的删法）──
    void RemoveTree(const OSString &path);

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
        if (path.IsEmpty())
            return;

        if (!filesystem::IsDirectory(path.c_str()))
        {
            filesystem::FileDelete(path);
            return;
        }

        TreeRemover remover;
        filesystem::EnumFileConfig config(path);

        config.proc_folder = true;
        config.proc_file   = true;
        config.sub_folder  = true;

        remover.Enum(&config);
        filesystem::DeletePath(path);
    }

    void CleanupRoot(const OSString &root)
    {
        filesystem::FileDelete(GetAssetManifestPath(root));
        filesystem::FileDelete(GetAssetManifestPath(root) + OS_TEXT(".tmp"));
        RemoveTree(root);
    }

    bool WriteFile(const OSString &folder, const OSString &name, const char *payload)
    {
        filesystem::MakePath(folder);

        const OSString full = filesystem::JoinPathWithFilename(folder, name);

        return filesystem::SaveMemoryToFile(full, payload,
                                           static_cast<int64>(strlen(payload))) > 0;
    }

    /// 把整个流读进 AnsiString；本函数负责 delete 掉流
    bool ReadAll(io::InputStream *is, AnsiString &out)
    {
        if (is == nullptr)
            return false;

        ValueArray<char> buf;
        int cap   = 256;
        int total = 0;

        buf.Resize(cap);

        for (;;)
        {
            const int64 got = is->Read(buf.GetData() + total, cap - total);

            if (got <= 0)
                break;

            total += static_cast<int>(got);

            if (total == cap)
            {
                cap *= 2;
                buf.Resize(cap);
            }
        }

        out = AnsiString(buf.GetData(), total);

        delete is;
        return true;
    }

    /**
     * 可控容器：把「能否枚举」与「能否取字节」解耦。
     *
     * 桌面端跑的是目录容器（能枚举），而 AAsset 拿不到子目录名、无法递归。
     * 这个替身让「不可枚举 + 无清单 ⇒ 拒绝挂载」这条分支不依赖 NDK 也可测。
     */
    class FakeBlobProvider : public AndroidBlobProvider
    {
        OSString              root;
        bool                  enumerable;
        AnsiString            tag;
        AndroidBlobProvider   *inner;

    public:

        FakeBlobProvider(const OSString &in_root,bool in_enumerable,const AnsiString &in_tag)
            :root(in_root),enumerable(in_enumerable),tag(in_tag)
        {
            inner = CreateDirectoryBlobProvider(root);
        }

        ~FakeBlobProvider() override { delete inner; }

        bool CanEnumerate()const override { return enumerable; }

        const char *GetProviderName()const override { return tag.c_str(); }

        bool Exists(const U8String &path) override { return inner->Exists(path); }

        bool Stat(const U8String &path,SourceEntry &out) override { return inner->Stat(path,out); }

        io::InputStream *Open(const U8String &path) override { return inner->Open(path); }

        int ListDirectory(const U8String &dir,ManagedArray<SourceEntry> &out) override
        {
            return enumerable ? inner->ListDirectory(dir,out) : -1;
        }

        AndroidBlobProvider *Clone()const override
        {
            return new FakeBlobProvider(root,enumerable,tag);
        }
    };

    const char *kHeroText = "{\"mesh\":\"hero\"}";
    const char *kTexText  = "PNG-ish-bytes";

    bool BuildPlainTree(const OSString &root)
    {
        const OSString models = filesystem::JoinPathWithFilename(root,OS_TEXT("models"));

        return WriteFile(models,OS_TEXT("hero.geo.toml"),kHeroText)
            && WriteFile(models,OS_TEXT("hero.tex.png"),kTexText);
    }

    // ── 1. 保留段的解析与往返 ────────────────────────────────────────────
    void TestReservedSegments()
    {
        struct Case { const char *uri; const char *name; AssetSourceKind kind; };

        const Case cases[] =
        {
            { "geo:apk:models/hero.geo.toml",  "apk",  AssetSourceKind::AndroidPackage  },
            { "geo:ext:models/hero.geo.toml",  "ext",  AssetSourceKind::ExternalStorage },
            { "geo:data:models/hero.geo.toml", "data", AssetSourceKind::AppData         },
        };

        for (const Case &c : cases)
        {
            const AssetURI uri = AssetURI::Parse(OS(c.uri));

            Check(uri.type == AssetType::Geometry,c.uri,"类型段应为 geo");
            Check(uri.source == c.kind,c.uri,"来源段与枚举不符");
            Check(uri.pack_name == AnsiString(c.name),c.uri,"保留名应回填 pack_name");
            Check(uri.IsMounted(),c.uri,"保留段应视为已挂载资源包");
            Check(!uri.IsPack(),c.uri,"IsPack() 语义不变（仍只认 pack(...)）");
            CheckText(uri.ToString(),OS(c.uri),"ToString 往返");
        }

        // 省略类型段
        const AssetURI bare = AssetURI::Parse(OS_TEXT("apk:models/hero.geo.toml"));

        Check(bare.source == AssetSourceKind::AndroidPackage,"省略类型时仍识别 apk");
        Check(bare.type == AssetType::Unknown,"省略类型时 type 保持 Unknown");
        Check(bare.IsMounted(),"省略类型时 IsMounted()");

        // 大小写不敏感
        const AssetURI upper = AssetURI::Parse(OS_TEXT("geo:APK:a.b"));

        Check(upper.source == AssetSourceKind::AndroidPackage,"APK 大写应识别");
        Check(upper.pack_name == "apk","大写应归一为小写保留名");

        // 旧式 `geo:pack:foo`（裸 pack，不带括号）**从来不是**合法来源段：表里没有
        // pack，解析落回「整段当 target」的历史行为。改动前后都必须一致，否则说明
        // 新枚举把历史 URI 抢走了。
        const AssetURI legacy = AssetURI::Parse(OS_TEXT("geo:pack:foo"));

        Check(legacy.source == AssetSourceKind::Unknown,"裸 pack 不是合法来源段");
        Check(!legacy.IsPack(),"裸 pack 没有括号参数，不是包裹定位");
        Check(!legacy.IsMounted(),"裸 pack 没有挂载名，IsMounted() 应为 false");
        Check(legacy.pack_name.IsEmpty(),"裸 pack 不应回填 pack_name");
        CheckText(legacy.target,OS_TEXT("pack:foo"),"裸 pack 整段落回 target");
        CheckText(legacy.ToString(),OS_TEXT("geo:pack:foo"),"裸 pack ToString 往返不变");

        // pack(res) 归入「已挂载」
        Check(AssetURI::Parse(OS_TEXT("geo:pack(res):a.b")).IsMounted(),"pack(res) 的 IsMounted()");
    }

    // ── 2. 保留挂载名 + 名字表 + 挂载表名单 ──────────────────────────────
    void TestReservedNames()
    {
        Check(IsReservedMountName("apk"),"apk 是保留名");
        Check(IsReservedMountName("APK"),"保留名大小写不敏感");
        Check(IsReservedMountName("ext"),"ext 是保留名");
        Check(IsReservedMountName("data"),"data 是保留名");

        Check(!IsReservedMountName("res"),"res 不是保留名");
        Check(!IsReservedMountName("pack"),"pack 不是保留名");
        Check(!IsReservedMountName("builtin"),"builtin 不是保留名");
        Check(!IsReservedMountName(AnsiString()),"空名不是保留名");

        Check(ParseAssetSourceKind("apk") == AssetSourceKind::AndroidPackage,"名字表 apk");
        Check(ParseAssetSourceKind("ext") == AssetSourceKind::ExternalStorage,"名字表 ext");
        Check(ParseAssetSourceKind("data") == AssetSourceKind::AppData,"名字表 data");
        Check(GetAssetSourceKindName(AssetSourceKind::AndroidPackage) == AnsiString("apk"),"名字表回写 apk");
        // 裸 `pack` 段**刻意**不在名字表里：只有 `pack(name)` 才是合法定位段。
        // 若这里变成 Pack，`geo:pack:foo` 就会被当成包裹段，历史 URI 语义跟着变。
        Check(ParseAssetSourceKind("pack") == AssetSourceKind::Unknown,"裸 pack 段不解析为 Pack");
        Check(GetAssetSourceKindName(AssetSourceKind::Pack) == AnsiString("pack"),"Pack 仍可回写名字（供 pack(name) 用）");
    }

    void TestSourceNameEnumeration()
    {
        // 挂载一个真实存在的容器根：不存在的根会被拒绝（见 TestScanBackedMount 的反面）。
        const OSString root = OS_TEXT("_android_names_tmp");

        CleanupRoot(root);
        Check(BuildPlainTree(root),"建出名单测试用的目录树");

        AndroidBlobProvider *p1 = CreateDirectoryBlobProvider(root);
        AndroidBlobProvider *p2 = CreateDirectoryBlobProvider(root);

        Check(CreateSourceByAndroidPackage(AnsiString("enum_a"),nullptr,p1) != nullptr,"挂载 enum_a");
        Check(CreateSourceByAndroidPackage(AnsiString("enum_b"),nullptr,p2) != nullptr,"挂载 enum_b");

        ManagedArray<AnsiString> names;
        const int count = GetAssetsSourceNames(names);

        Check(count >= 2,"名单数量至少 2");
        Check(names.GetCount() == count,"返回数量与数组长度一致");
        Check(IsMountedName("enum_a"),"名单里含 enum_a");
        Check(IsMountedName("enum_b"),"名单里含 enum_b");
        Check(!IsMountedName("apk"),"apk 此时不该在挂载表里");

        ManagedArray<AnsiString> empty;
        Check(GetAssetsSourceNames(empty) >= 0,"传空数组不应崩溃");

        Check(UnregisterAssetsSource(AnsiString("enum_a")),"注销 enum_a");
        Check(UnregisterAssetsSource(AnsiString("enum_b")),"注销 enum_b");

        delete p1;
        delete p2;

        CleanupRoot(root);
    }

    // ── 3. 无清单：现场扫描 ─────────────────────────────────────────────
    void TestScanBackedMount()
    {
        const OSString root = OS_TEXT("_android_scan_tmp");

        CleanupRoot(root);
        Check(BuildPlainTree(root),"建出临时目录树");

        AndroidBlobProvider *prov = CreateDirectoryBlobProvider(root);

        AssetSource *src = CreateSourceByAndroidPackage(AnsiString("scan"),nullptr,prov);

        Check(src != nullptr,"目录容器挂载成功");

        delete prov;    // 后端持有的是副本，调用方仍可释放自己那份

        if (src == nullptr)
        {
            CleanupRoot(root);
            return;
        }

        // IsReadOnly / SaveManifest 是本后端特有的**非虚**附加接口，须向下转型调用。
        AssetSourceAndroid *apk_src = static_cast<AssetSourceAndroid*>(src);

        Check(apk_src->IsReadOnly(),"Android 包内只读");
        Check(!src->hasAnonymousAccess(),"无匿名（位置）访问");
        Check(src->hasNameAccess(),"有名字访问");
        Check(!src->hasPositionAccess(),"无位置访问");
        Check(src->HasIndexTable(),"扫描后应有索引表");
        Check(src->GetIndexTable() != nullptr && src->GetIndexTable()->GetCount() >= 1,"索引非空");

        AssetIndexEntry hero;

        Check(src->GetIndexTable()->FindByPath(AssetType::Geometry,U8("models/hero"),hero),
              "索引到 models/hero");
        Check(!hero.id.IsZero(),"扫描应生成 AssetID");
        Check(hero.physical_path == U8("models/hero.geo.toml"),"缺省逻辑路径回退物理路径");

        Check(src->Exists(U8("models/hero.geo.toml")),"Exists 物理路径");
        Check(src->Exists(AssetType::Geometry,U8("models/hero")),"Exists 逻辑路径");
        Check(src->Exists(hero.id),"Exists by ID");
        Check(!src->Exists(U8("models/missing.geo.toml")),"不存在的文件应返回 false");
        Check(!src->Exists(U8("models/../escape")),"越界路径应拒绝");
        Check(!src->Exists(U8("/abs/path")),"绝对路径应拒绝");
        Check(!src->Exists(AssetID()),"无效 ID 应拒绝");
        Check(src->Open(AssetID()) == nullptr,"无效 ID 取流应失败");

        SourceEntry st;

        Check(src->Stat(U8("models/hero.geo.toml"),st),"Stat 物理路径");
        Check(st.size == static_cast<uint64>(strlen(kHeroText)),"Stat 尺寸正确");
        Check(!st.is_directory,"Stat 不是目录");
        Check(!src->Stat(U8("models/../escape"),st),"Stat 越界应拒绝");

        AnsiString content;

        Check(ReadAll(src->Open(U8("models/hero.geo.toml")),content) && content == AnsiString(kHeroText),
              "按物理路径取字节");

        content.Clear();
        Check(ReadAll(src->Open(AssetType::Geometry,U8("models/hero")),content) && content == AnsiString(kHeroText),
              "按逻辑路径取字节");

        content.Clear();
        Check(ReadAll(src->Open(hero.id),content) && content == AnsiString(kHeroText),
              "按 AssetID 取字节");

        // Seek 可用性（等价于 AASSET_MODE_RANDOM 的要求）
        io::InputStream *is = src->Open(U8("models/hero.geo.toml"));

        Check(is != nullptr,"可再次打开同一文件");

        if (is != nullptr)
        {
            Check(is->CanSeek(),"目录容器应可 Seek");
            Check(is->Seek(8,hgl::io::SeekOrigin::Begin) == 8,"Seek 到偏移 8");

            char head[8];
            const int64 got  = is->Read(head,sizeof(head));
            const AnsiString tail(head,static_cast<int>(got));

            Check(tail == AnsiString("\"hero\"}"),"Seek 后从偏移 8 读到剩余内容");

            delete is;
        }

        ManagedArray<SourceEntry> listing;

        Check(src->ListDirectory(U8("models"),listing) >= 0,"ListDirectory 成功");
        Check(listing.GetCount() == 2,"models 下应有 2 个文件");

        listing.Clear();
        Check(src->ListDirectory(U8("models/../"),listing) < 0,"ListDirectory 越界应失败");

        listing.Clear();
        Check(src->ListDirectory(U8("models/hero.geo.toml"),listing) < 0,"对文件列举应失败");

        Check(!apk_src->SaveManifest(nullptr),"包内不可写清单");

        Check(UnregisterAssetsSource(AnsiString("scan")),"注销 scan");
        CleanupRoot(root);
    }

    // ── 4. 有清单：清单决定身份 ─────────────────────────────────────────
    void TestManifestPreferred()
    {
        const OSString root = OS_TEXT("_android_manifest_tmp");

        CleanupRoot(root);
        Check(BuildPlainTree(root),"建出临时目录树");

        // 先用文件系统后端扫一遍并把清单落盘（等价于打包期烘焙）
        AssetSource *fs = CreateSourceByFilesystem(AnsiString("fs_bake"),root,false);

        Check(fs != nullptr,"文件系统后端挂载（用于生成清单）");

        AssetID baked_id;

        if (fs != nullptr && fs->GetIndexTable() != nullptr)
        {
            AssetIndexEntry hero;

            Check(fs->GetIndexTable()->FindByPath(AssetType::Geometry,U8("models/hero"),hero),
                  "文件系统扫描索引到 hero");

            baked_id = hero.id;

            AssetManifestInfo info;
            info.pack_name = "apk";

            Check(SaveAssetManifest(GetAssetManifestPath(root),*fs->GetIndexTable(),info,nullptr),
                  "写出清单");
        }

        UnregisterAssetsSource(AnsiString("fs_bake"));

        // 清单落盘后再加一个没进清单的文件
        Check(WriteFile(filesystem::JoinPathWithFilename(root,OS_TEXT("models")),
                        OS_TEXT("late.geo.toml"),"{\"mesh\":\"late\"}"),"写入未登记的文件");

        AndroidBlobProvider *prov = CreateDirectoryBlobProvider(root);

        AssetSource *apk = CreateSourceByAndroidPackage(AnsiString("apk1"),nullptr,prov);

        Check(apk != nullptr,"有清单时挂载成功");

        if (apk != nullptr)
        {
            AssetIndexEntry hero;

            Check(apk->GetIndexTable()->FindByPath(AssetType::Geometry,U8("models/hero"),hero),
                  "清单命中 hero");
            Check(hero.id == baked_id,"清单里的身份必须原样保留（不得重算 ID）");
            Check(hero.physical_path == U8("models/hero.geo.toml"),"清单里的物理路径");

            AssetIndexEntry late;

            Check(!apk->GetIndexTable()->FindByPath(AssetType::Geometry,U8("models/late"),late),
                  "未登记的文件不进索引（清单为准）");
            Check(apk->Exists(U8("models/late.geo.toml")),
                  "未经索引仍可按包内路径直读（清单管身份，不管可达性）");
            Check(!apk->Exists(AssetType::Geometry,U8("models/late")),
                  "未登记 ⇒ 没有逻辑寻址入口");

            AnsiString content;

            Check(ReadAll(apk->Open(U8("models/hero.geo.toml")),content) && content == AnsiString(kHeroText),
                  "清单模式下取字节正确");

            UnregisterAssetsSource(AnsiString("apk1"));
        }

        // 删掉清单 ⇒ 回落现场扫描 ⇒ 未登记文件获得身份
        filesystem::FileDelete(GetAssetManifestPath(root));

        AssetSource *rescan = CreateSourceByAndroidPackage(AnsiString("apk2"),nullptr,prov);

        Check(rescan != nullptr,"无清单时回落到扫描");

        if (rescan != nullptr)
        {
            AssetIndexEntry late;

            Check(rescan->GetIndexTable()->FindByPath(AssetType::Geometry,U8("models/late"),late),
                  "扫描后未登记文件也有身份");
            Check(rescan->Exists(AssetType::Geometry,U8("models/late")),"扫描后可逻辑寻址");

            UnregisterAssetsSource(AnsiString("apk2"));
        }

        delete prov;
        CleanupRoot(root);
    }

    // ── 5. 失败分支 ────────────────────────────────────────────────────
    void TestBrokenManifest()
    {
        const OSString root = OS_TEXT("_android_broken_tmp");

        CleanupRoot(root);
        Check(BuildPlainTree(root),"建出临时目录树");
        Check(WriteFile(root,OS_TEXT(".asset_manifest.toml"),"[[asset]\nnot valid toml {{{"),"写入损坏清单");

        AndroidBlobProvider *prov = CreateDirectoryBlobProvider(root);

        AnsiString error;
        AssetSource *src = CreateSourceByAndroidPackage(AnsiString("broken"),nullptr,prov,&error);

        Check(src == nullptr,"清单损坏时挂载必须失败（不静默降级为扫描）");
        Check(!error.IsEmpty(),"应给出失败原因");
        Check(Contains(error,"manifest"),"失败原因应提及清单（out_error 是英文诊断串）");
        Check(Contains(error,"corrupt"),"损坏清单要说明是损坏");
        Check(!IsMountedName("broken"),"失败的挂载不得留在挂载表里");

        delete prov;
        CleanupRoot(root);
    }

    void TestNonEnumerableWithoutManifest()
    {
        const OSString root = OS_TEXT("_android_nonenum_tmp");

        CleanupRoot(root);
        Check(BuildPlainTree(root),"建出临时目录树");

        FakeBlobProvider opaque(root,false,"opaque");

        AnsiString error;
        AssetSource *src = CreateSourceByAndroidPackage(AnsiString("opaque1"),nullptr,&opaque,&error);

        Check(src == nullptr,"不可枚举且无清单 ⇒ 挂载失败");
        Check(Contains(error,"manifest"),"应提示需要随包清单");
        Check(Contains(error,"cannot be enumerated"),"应说明容器不可枚举");

        // 同容器 + 清单 ⇒ 成功，且仍能取字节；列举仍不可用
        AssetSource *fs = CreateSourceByFilesystem(AnsiString("fs_bake2"),root,false);

        if (fs != nullptr && fs->GetIndexTable() != nullptr)
        {
            AssetManifestInfo info;
            info.pack_name = "apk";

            Check(SaveAssetManifest(GetAssetManifestPath(root),*fs->GetIndexTable(),info,nullptr),
                  "为不可枚举容器写清单");
        }

        UnregisterAssetsSource(AnsiString("fs_bake2"));

        AssetSource *ok = CreateSourceByAndroidPackage(AnsiString("opaque2"),nullptr,&opaque);

        Check(ok != nullptr,"不可枚举但有清单 ⇒ 挂载成功");

        if (ok != nullptr)
        {
            AnsiString content;

            Check(ok->Exists(U8("models/hero.geo.toml")),"有清单时 Exists");
            Check(ReadAll(ok->Open(U8("models/hero.geo.toml")),content) && content == AnsiString(kHeroText),
                  "有清单时取字节");

            ManagedArray<SourceEntry> listing;
            Check(ok->ListDirectory(U8("models"),listing) < 0,"不可枚举容器的 ListDirectory 应失败");

            UnregisterAssetsSource(AnsiString("opaque2"));
        }

        CleanupRoot(root);
    }

    // ── 6. provider 所有权：后端用副本 ──────────────────────────────────
    void TestProviderOwnership()
    {
        const OSString root = OS_TEXT("_android_owner_tmp");

        CleanupRoot(root);
        Check(BuildPlainTree(root),"建出临时目录树");

        AndroidBlobProvider *global = CreateDirectoryBlobProvider(root);

        SetAndroidBlobProvider(global);
        Check(GetAndroidBlobProvider() == global,"取回全局注入者");

        AssetSource *src = CreateSourceByAndroidPackage(AnsiString("owner"));

        Check(src != nullptr,"未显式指定 provider 时用全局注入者");

        if (src != nullptr)
            Check(src->Exists(U8("models/hero.geo.toml")),"经全局注入者取到内容");

        // 注销后端：若后端误持有全局对象，这里就会把它一起析构掉。
        Check(UnregisterAssetsSource(AnsiString("owner")),"注销后端");
        Check(GetAndroidBlobProvider() == global,"注销后端后全局 provider 仍在");
        Check(global->Exists(U8("models/hero.geo.toml")),"全局 provider 仍可用（后端持有的是副本）");

        // 无容器时明确失败
        AnsiString error;
        SetAndroidBlobProvider(nullptr);
        Check(GetAndroidBlobProvider() == nullptr,"撤销注入");
        Check(CreateSourceByAndroidPackage(AnsiString("nogood"),nullptr,nullptr,&error) == nullptr,
              "无容器时挂载应失败");
        Check(!error.IsEmpty(),"无容器时给出原因");

        SetAndroidBlobProvider(global);   // 所有权交给全局，之后不再直接 delete
        Check(GetAndroidBlobProvider() != nullptr,"重新注入生效");

        CleanupRoot(root);
    }

    // ── 7. 最终验收：同一 URI 经统一入口取流 ───────────────────────────
    void TestUnifiedURIAccess()
    {
        const OSString root = OS_TEXT("_android_uri_tmp");

        CleanupRoot(root);
        Check(BuildPlainTree(root),"建出临时目录树");

        AndroidBlobProvider *prov = CreateDirectoryBlobProvider(root);

        Check(CreateSourceByAndroidPackage(AnsiString(),nullptr,prov) != nullptr,
              "空挂载名默认落到保留名 apk");
        Check(IsMountedName("apk"),"默认挂在 apk");

        const OSString text = OS_TEXT("geo:apk:models/hero.geo.toml");

        const AssetURI parsed = AssetURI::Parse(text);

        Check(parsed.IsMounted(),"URI 是已挂载包");
        Check(parsed.source == AssetSourceKind::AndroidPackage,"URI 来源段");

        AnsiString content;

        Check(ReadAll(OpenAssetStream(parsed),content),"统一入口按 URI 对象取流");
        Check(content == AnsiString(kHeroText),"统一入口取到的字节正确");

        content.Clear();
        Check(ReadAll(OpenAssetStream(text),content),"统一入口直接吃 URI 文本");
        Check(content == AnsiString(kHeroText),"URI 文本取流字节正确");

        // 类型段省略时同样工作
        content.Clear();
        Check(ReadAll(OpenAssetStream(OS_TEXT("apk:models/hero.geo.toml")),content),
              "省略类型段的 URI 取流");
        Check(content == AnsiString(kHeroText),"省略类型段字节正确");

        AnsiString error;
        Check(OpenAssetStream(OS_TEXT("geo:apk:models/none.geo.toml"),AssetType::Geometry,&error) == nullptr,
              "不存在的包内文件取流失败");

        // 未挂载的保留名（桌面上 ext / data 没有真路径）应给出可诊断的失败
        error.Clear();
        Check(OpenAssetStream(OS_TEXT("geo:ext:models/hero.geo.toml"),AssetType::Geometry,&error) == nullptr,
              "未挂载 ext 时取流失败");
        Check(!error.IsEmpty(),"未挂载时给出原因");

        UnregisterAssetsSource(AnsiString("apk"));
        delete prov;
        CleanupRoot(root);
    }

    // ── 8. 自动挂载：非 Android 必须明确失败而非假成功 ──────────────────
    void TestAutoMountGuard()
    {
        AnsiString error;
        const bool ok = AutoMountAndroidSources(&error);

#if !defined(__ANDROID__)
        Check(!ok,"桌面平台上自动挂载应明确失败");
        Check(!error.IsEmpty(),"应说明失败原因");
        Check(!IsMountedName("apk"),"失败后不应残留 apk 挂载");
        Check(!IsMountedName("ext"),"失败后不应残留 ext 挂载");
        Check(!IsMountedName("data"),"失败后不应残留 data 挂载");
#else
        Check(ok,"Android 上自动挂载应成功");
#endif
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestAssetSourceAndroid"));

    TestReservedSegments();
    TestReservedNames();
    TestSourceNameEnumeration();
    TestScanBackedMount();
    TestManifestPreferred();
    TestBrokenManifest();
    TestNonEnumerableWithoutManifest();
    TestProviderOwnership();
    TestUnifiedURIAccess();
    TestAutoMountGuard();

    ClearAssetsSource();

    if (g_fail != 0)
    {
        GLogError(u8"=== TestAssetSourceAndroid: %d 通过 / %d 失败 ===", g_pass, g_fail);
        return 1;
    }

    GLogInfo(u8"=== TestAssetSourceAndroid: %d 项全部通过 ===", g_pass);
    return 0;
}
