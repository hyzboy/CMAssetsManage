#include<hgl/asset/AssetSourceAndroid.h>
#include<hgl/asset/AssetURI.h>
#include<hgl/asset/AssetManifest.h>
#include<hgl/asset/AssetID.h>
#include<hgl/asset/SystemPath.h>
#include<hgl/filesystem/EnumFile.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/platform/Platform.h>
#include<hgl/log/Log.h>
#include<hgl/Charset.h>

#if defined(__ANDROID__)
#include<android/asset_manager.h>
#include<android/asset_manager_jni.h>
#endif//__ANDROID__

namespace hgl::asset
{
    namespace
    {
        AndroidBlobProvider *injected_blob_provider = nullptr;
        void                *android_asset_manager  = nullptr;

        /// 清单是文本，量级在几十 KB；超过这个上限说明拿到的不是清单。
        static const int64 kMaxManifestBytes = 16*1024*1024;

        /// 文件头 ID 嗅探的读取量，与 `ExtractAssetIDFromHeader` 的约定一致。
        static const int64 kHeaderSniffBytes = 512;

        /// `models/hero.geo.toml` → `hero.geo.toml`。路径已规范化为 '/' 分隔。
        U8String LastSegment(const U8String &path)
        {
            const int slash=path.FindRightChar(u8char('/'));
            return (slash>=0)?path.SubString(slash+1):path;
        }

        // ── AAsset：Android 上真正的包内容器 ─────────────────────────────────
#if defined(__ANDROID__)
        /**
         * `AAsset` 的流封装。
         *
         * 用 `AASSET_MODE_RANDOM` 打开：`InputStream` 契约要求 `Seek`/`Peek`/
         * `Restart`，而 `AASSET_MODE_STREAMING` 只能顺序读，`Unknown` 模式下
         * 一旦资源被压缩过 `AAsset_seek` 直接失败。宁可多占内存也要保住语义。
         *
         * 关闭后所有方法返回失败值而不是崩溃 —— 上层持有流的顺序无法保证，
         * 提前 `Close()` 之后再读一次是可能发生的真实调用序列。
         */
        class AndroidAssetStream:public io::InputStream
        {
            AAsset *asset;
            bool    closed;

        public:

            AndroidAssetStream(AAsset *a):asset(a),closed(false) {}

            ~AndroidAssetStream() override
            {
                if(!closed&&asset)
                    AAsset_close(asset);
            }

            void Close() override
            {
                if(!closed&&asset)
                    AAsset_close(asset);

                closed = true;
                asset  = nullptr;
            }

            int64 Read(void *buf,int64 len) override
            {
                if(closed||asset==nullptr||buf==nullptr||len<=0)
                    return -1;

                const int got=AAsset_read(asset,(size_t)len);

                return (got<0)?-1:got;
            }

            int64 Peek(void *buf,int64 len) override
            {
                const int64 save=Tell();

                const int64 got=Read(buf,len);

                if(got>0&&save>=0&&AAsset_seek64(asset,(off64_t)save,SEEK_SET)<0)
                    return -1;

                return got;
            }

            bool CanRestart()const override { return !closed&&asset!=nullptr; }
            bool CanSeek()const override    { return !closed&&asset!=nullptr; }
            bool CanSize()const override    { return !closed&&asset!=nullptr; }
            bool CanPeek()const override    { return !closed&&asset!=nullptr; }

            bool Restart() override
            {
                return Seek(0,SeekOrigin::Begin)>=0;
            }

            int64 Skip(int64 len) override
            {
                if(len<=0)
                    return 0;

                return Seek(len,SeekOrigin::Current);
            }

            int64 Seek(int64 offset,SeekOrigin origin) override
            {
                if(closed||asset==nullptr)
                    return -1;

                int whence;

                switch(origin)
                {
                    case SeekOrigin::Begin  :whence=SEEK_SET;break;
                    case SeekOrigin::Current:whence=SEEK_CUR;break;
                    case SeekOrigin::End    :whence=SEEK_END;break;
                    default:return -1;
                }

                const off64_t pos=AAsset_seek64(asset,(off64_t)offset,whence);

                return (pos<0)?-1:(int64)pos;
            }

            int64 Tell()const override
            {
                if(closed||asset==nullptr)
                    return -1;

                return (int64)AAsset_tell64(asset);
            }

            int64 GetSize()const override
            {
                if(closed||asset==nullptr)
                    return -1;

                return (int64)AAsset_getLength64(asset);
            }

            int64 Available()const override
            {
                if(closed||asset==nullptr)
                    return -1;

                return (int64)AAsset_getRemainingLength64(asset);
            }
        };//class AndroidAssetStream

        class AAssetBlobProvider:public AndroidBlobProvider
        {
            AAssetManager *manager;

        public:

            explicit AAssetBlobProvider(AAssetManager *m):manager(m) {}

            bool CanEnumerate()const override { return false; }

            const char *GetProviderName()const override { return "aasset"; }

            AndroidBlobProvider *Clone()const override
            {
                return (manager!=nullptr)?new AAssetBlobProvider(manager):nullptr;
            }

            bool Exists(const U8String &rel_path) override
            {
                AAsset *a=OpenAsset(rel_path);

                if(a==nullptr)
                    return false;

                AAsset_close(a);
                return true;
            }

            bool Stat(const U8String &rel_path,SourceEntry &out) override
            {
                AAsset *a=OpenAsset(rel_path);

                if(a==nullptr)
                    return false;

                const off64_t len=AAsset_getLength64(a);

                AAsset_close(a);

                out.name        =LastSegment(rel_path);
                out.path        =rel_path;
                out.size        =static_cast<uint64>((len<0)?0:len);
                out.mtime       =0;         // AAsset 不提供修改时间
                out.is_directory=false;

                return true;
            }

            io::InputStream *Open(const U8String &rel_path) override
            {
                AAsset *a=OpenAsset(rel_path);

                if(a==nullptr)
                    return nullptr;

                return new AndroidAssetStream(a);
            }

        private:

            /**
             * `AAssetManager_open` 要的是**相对 `assets/` 根**的 UTF-8 路径，
             * 且返回 NULL 既可能是「不存在」也可能是「是目录」—— 这里不做区分，
             * 目录判定由 `ListDirectory` 负责（而它做不到，见 `CanEnumerate`）。
             */
            AAsset *OpenAsset(const U8String &rel_path)
            {
                if(manager==nullptr||rel_path.IsEmpty())
                    return nullptr;

                return AAssetManager_open(manager,reinterpret_cast<const char *>(rel_path.c_str()),
                                          AASSET_MODE_RANDOM);
            }
        };//class AAssetBlobProvider
#endif//__ANDROID__

        /**
         * 单层目录枚举（`ListDirectory` 用）。
         *
         * 不用 `filesystem::GetFileInfoList`：它只转发 `ProcFile`，目录项会被
         * 静默丢掉，而容器枚举必须同时给出子目录。平台差异同 `AssetSourceFilesystem.cpp`：
         * Windows 走 `ProcFolderEnd`，POSIX 走 `ProcFolderBegin`。
         */
        class BlobListEnumerator:public filesystem::EnumFile
        {
            ManagedArray<SourceEntry> *out_list;
            const U8String            &base_rel;

        private:

            void Append(const filesystem::FileInfo &fi,bool is_directory)
            {
                SourceEntry entry;

                entry.name        =ToU8String(OSString(fi.name));
                entry.path        =base_rel.IsEmpty()?entry.name:(base_rel+U8String(u8"/")+entry.name);
                entry.size        =is_directory?0:fi.size;
                entry.mtime       =fi.mtime;
                entry.is_directory=is_directory;

                out_list->Create(entry);
            }

        protected:

#if HGL_OS == HGL_OS_Windows
            void ProcFolderEnd(struct filesystem::EnumFileConfig *,
                               struct filesystem::EnumFileConfig *,
                               filesystem::FileInfo &fi) override
            {
                Append(fi,true);
            }
#else
            void ProcFolderBegin(struct filesystem::EnumFileConfig *,
                                 struct filesystem::EnumFileConfig *,
                                 filesystem::FileInfo &fi) override
            {
                Append(fi,true);
            }
#endif//HGL_OS == HGL_OS_Windows

            void ProcFile(struct filesystem::EnumFileConfig *,filesystem::FileInfo &fi) override
            {
                Append(fi,false);
            }

        public:

            BlobListEnumerator(ManagedArray<SourceEntry> *list,const U8String &base)
                :out_list(list),base_rel(base) {}
        };//class BlobListEnumerator

        /**
         * 把磁盘上一个只读目录当成容器。
         *
         * 它同时服务三个场景：单元测试（在桌面平台上跑 Android 后端的同一套断言）、
         * 「APK 资源提前解包到某目录」的部署形态，以及桌面平台上想复用只读后端的场合。
         *
         * `Open` 直接交一个 `FileInputStream`：有真路径时没必要先把整个文件读进内存。
         */
        class DirectoryBlobProvider:public AndroidBlobProvider
        {
            OSString root;

        public:

            explicit DirectoryBlobProvider(const OSString &r):root(r) {}

            const char *GetProviderName()const override { return "directory"; }

            AndroidBlobProvider *Clone()const override { return new DirectoryBlobProvider(root); }

            bool Exists(const U8String &rel_path) override
            {
                SourceEntry tmp;
                return Stat(rel_path,tmp);
            }

            bool Stat(const U8String &rel_path,SourceEntry &out) override
            {
                if(rel_path.IsEmpty())
                    return false;

                filesystem::FileInfo fi;

                if(!filesystem::GetFileInfo(MakeFull(rel_path).c_str(),fi))
                    return false;

                out.name        =LastSegment(rel_path);
                out.path        =rel_path;
                out.size        =fi.is_directory?0:fi.size;
                out.mtime       =fi.mtime;
                out.is_directory=fi.is_directory;

                return true;
            }

            io::InputStream *Open(const U8String &rel_path) override
            {
                if(rel_path.IsEmpty())
                    return nullptr;

                const OSString full=MakeFull(rel_path);

                if(!filesystem::FileCanRead(full))
                    return nullptr;

                io::FileInputStream *fis=new io::FileInputStream;

                if(fis->Open(full))
                    return fis;

                delete fis;
                return nullptr;
            }

            int ListDirectory(const U8String &rel_dir,ManagedArray<SourceEntry> &out) override
            {
                const OSString folder=rel_dir.IsEmpty()?root:MakeFull(rel_dir);

                if(!filesystem::IsDirectory(folder.c_str()))
                    return -1;

                const int before=out.GetCount();

                filesystem::EnumFileConfig config(folder);

                config.proc_folder=true;
                config.proc_file  =true;
                config.sub_folder =false;

                BlobListEnumerator enumerator(&out,rel_dir);

                enumerator.Enum(&config);

                return out.GetCount()-before;
            }

        private:

            OSString MakeFull(const U8String &rel)const
            {
                return filesystem::JoinPathWithFilename(root,ToOSString(rel));
            }
        };//class DirectoryBlobProvider

        /// 把容器里的一个文本文件整个读进 `buf`（末尾补 `\0`，便于按 C 字符串复用）。
        bool ReadBlobText(AndroidBlobProvider *provider,const U8String &rel,ValueArray<char> &buf,int64 *out_len)
        {
            if(out_len)
                *out_len=0;

            if(provider==nullptr)
                return false;

            io::InputStream *is=provider->Open(rel);

            if(is==nullptr)
                return false;

            bool ok=false;

            const int64 size=is->CanSize()?is->GetSize():-1;

            if(size>=0)
            {
                if(size>0&&size<=kMaxManifestBytes)
                {
                    buf.Resize(static_cast<int>(size)+1);

                    char *base=buf.GetData();

                    const int64 got=(base!=nullptr)?is->ReadFully(base,size):-1;

                    if(got>0)
                    {
                        base[got]='\0';
                        if(out_len)*out_len=got;
                        ok=true;
                    }
                    else
                        buf.Clear();
                }
            }
            else
            {
                // 长度未知：分块读到 EOF。上限同样生效 —— 一个「没有长度又很大」的
                // 清单只可能是拿错了文件，不能让它把内存吃光。
                const int64 chunk=64*1024;

                for(;;)
                {
                    const int64 base=buf.GetCount();

                    if(base>=kMaxManifestBytes)
                    {
                        GLogWarning(u8"[AssetSourceAndroid] 文本超过 %d KB，放弃读取",
                                    (int)(kMaxManifestBytes/1024));
                        buf.Clear();
                        break;
                    }

                    buf.Resize(static_cast<int>(base+chunk));

                    const int64 got=is->ReadFully(buf.GetData()+base,chunk);

                    if(got<=0)
                    {
                        buf.Resize(static_cast<int>(base));
                        break;
                    }

                    buf.Resize(static_cast<int>(base+got));

                    if(got<chunk)
                        break;
                }

                const int64 len=buf.GetCount();

                if(len>0)
                {
                    buf.Add('\0');          // 保证有终止符；不计入 *out_len
                    if(out_len)*out_len=len;
                    ok=true;
                }
            }

            delete is;
            return ok;
        }

        /// 读文件头尝试提取内嵌 ID（`ExtractAssetIDFromHeader` 的 provider 版）。
        bool SniffHeaderID(AndroidBlobProvider *provider,const U8String &rel,AssetID &out)
        {
            if(provider==nullptr||rel.IsEmpty())
                return false;

            io::InputStream *is=provider->Open(rel);

            if(is==nullptr)
                return false;

            char head[kHeaderSniffBytes];

            const int64 got=is->ReadFully(head,kHeaderSniffBytes);

            delete is;

            if(got<=0)
                return false;

            return ExtractAssetIDFromHeader(head,static_cast<size_t>(got),out);
        }
    }//namespace

    void SetAndroidBlobProvider(AndroidBlobProvider *provider)
    {
        if(provider==injected_blob_provider)
            return;

        delete injected_blob_provider;
        injected_blob_provider=provider;
    }

    AndroidBlobProvider *GetAndroidBlobProvider()
    {
        return injected_blob_provider;
    }

    void SetAndroidAssetManager(void *asset_manager)
    {
#if defined(__ANDROID__)
        android_asset_manager=asset_manager;
#else
        (void)asset_manager;
        GLogWarning(u8"[AssetSourceAndroid] SetAndroidAssetManager 在非 Android 平台无效果");
#endif//__ANDROID__
    }

    void *GetAndroidAssetManager()
    {
#if defined(__ANDROID__)
        return android_asset_manager;
#else
        return nullptr;
#endif//__ANDROID__
    }

    AndroidBlobProvider *CreateDirectoryBlobProvider(const OSString &root)
    {
        if(root.IsEmpty())
            return nullptr;

        return new DirectoryBlobProvider(root);
    }

    /**
     * 解析可用的容器：本次指定 → 已注入 → 平台默认。
     * 返回的是**新对象**（注入对象只出克隆），所有权交给调用方。
     */
    static AndroidBlobProvider *ResolveAndroidProvider(AndroidBlobProvider *specified,AnsiString *out_error)
    {
        AndroidBlobProvider *base=nullptr;
        const char          *from="specified";
        bool                 owned=false;    // 只有本函数自己 new 出来的那份才归它释放

        if(specified!=nullptr)
            base=specified;
        else
        {
            base=GetAndroidBlobProvider();
            from="injected";

            if(base==nullptr)
            {
#if defined(__ANDROID__)
                void *manager=GetAndroidAssetManager();

                if(manager!=nullptr)
                {
                    base=new AAssetBlobProvider(static_cast<AAssetManager *>(manager));
                    from="default";
                    owned=true;
                }
#endif//__ANDROID__
            }
        }

        if(base==nullptr)
        {
            if(out_error)
            {
                *out_error="no blob provider: call SetAndroidAssetManager (Android) "
                           "or SetAndroidBlobProvider / pass one explicitly";
            }
            return nullptr;
        }

        // 一律取副本：无论 provider 来自显式入参、全局注入还是默认 AAsset，
        // 本后端都只持有 Clone()。调用方保留自己那份的所有权 —— 挂载失败或
        // 注销时 delete 掉别人的对象会造成 double free（见 AssetSourceAndroid.h 的所有权约定）。
        AndroidBlobProvider *clone=base->Clone();

        if(clone==nullptr)
        {
            if(owned)
                delete base;

            if(out_error)
                *out_error=AnsiString("blob provider (")+AnsiString(from)+AnsiString(") clone failed");

            return nullptr;
        }

        // 只回收自己 new 的那份（Android 默认容器）。调用方传进来的、以及全局注入的
        // provider 都由其主人释放——本后端只用 Clone()，否则注销时会 double free。
        if(owned)
            delete base;

        return clone;
    }

    // ── AssetSourceAndroid ──────────────────────────────────────────────────

    bool AssetSourceAndroid::Normalize(const U8String &path,U8String &out)
    {
        if(path.IsEmpty())
        {
            out.Clear();        // 空串 = 容器根，`ListDirectory` 需要它
            return true;
        }

        return NormalizePackPath(path,out);
    }

    AssetSourceAndroid::AssetSourceAndroid(const AnsiString &sn,AndroidBlobProvider *prov,
                                           const AssetsSourceMountOptions &options)
        :AssetSource(sn)
    {
        provider=prov;

        mount_options=options;

        // 包内没有任何可写的地方。留着 save_manifest=true 只会让每次挂载
        // 静默地「保存失败」，日志里一排没有信息量的错误。
        mount_options.save_manifest=false;

        has_index=false;
    }

    AssetSourceAndroid::~AssetSourceAndroid()
    {
        delete provider;
        provider=nullptr;
    }

    const char *AssetSourceAndroid::GetProviderName()const
    {
        return (provider!=nullptr)?provider->GetProviderName():"none";
    }

    bool AssetSourceAndroid::FindIndexedEntry(const U8String &norm,AssetIndexEntry &out)const
    {
        if(!has_index||provider==nullptr||norm.IsEmpty())
            return false;

        ManagedArray<AssetIndexEntry> hits;

        if(index_table.FindByLogicalPath(norm,hits)<=0||hits.GetCount()<=0)
            return false;

        out=*hits[0];       // 容器内一个物理路径只对应一个逻辑路径，命中多条时取首条
        return true;
    }

    bool AssetSourceAndroid::Exists(const U8String &path)const
    {
        if(provider==nullptr)
            return false;

        U8String norm;

        if(!Normalize(path,norm))
            return false;

        if(norm.IsEmpty())
            return false;       // 容器根本身不是一个可取用的资产

        if(provider->Exists(norm))
            return true;

        // 包内路径与逻辑路径不是一回事（`models/hero.geo` 指向 `models/hero.geo.toml`）。
        // 索引里查得到就等价于存在——这是按 (类型,逻辑路径) 访问的唯一入口。
        AssetIndexEntry entry;

        return FindIndexedEntry(norm,entry)&&provider->Exists(entry.physical_path);
    }

    bool AssetSourceAndroid::Stat(const U8String &path,SourceEntry &out)const
    {
        if(provider==nullptr)
            return false;

        U8String norm;

        if(!Normalize(path,norm)||norm.IsEmpty())
            return false;

        if(provider->Stat(norm,out))
            return true;

        AssetIndexEntry entry;

        if(!FindIndexedEntry(norm,entry))
            return false;

        if(!provider->Stat(entry.physical_path,out))
            return false;

        out.path=norm;          // 对外报的是请求路径，不是包内物理路径
        return true;
    }

    io::InputStream *AssetSourceAndroid::Open(const U8String &path)
    {
        if(provider==nullptr)
            return nullptr;

        U8String norm;

        if(!Normalize(path,norm)||norm.IsEmpty())
            return nullptr;

        io::InputStream *is=provider->Open(norm);

        if(is!=nullptr)
            return is;

        AssetIndexEntry entry;

        if(!FindIndexedEntry(norm,entry))
            return nullptr;

        return provider->Open(entry.physical_path);
    }

    int AssetSourceAndroid::ListDirectory(const U8String &path,ManagedArray<SourceEntry> &out)const
    {
        if(provider==nullptr)
            return -1;

        U8String norm;

        if(!Normalize(path,norm))
            return -1;

        // `provider` 是指针成员：const 成员函数里指向的对象仍是可变的，无需 const_cast。
        return provider->ListDirectory(norm,out);
    }

    bool AssetSourceAndroid::SaveManifest(AnsiString *out_error)
    {
        if(out_error)
            *out_error="read-only pack: no writable location for the manifest";

        return false;
    }

    /**
     * 现场枚举容器建索引。
     *
     * 与文件系统后端的三点差别：
     *   · 枚举走 provider，`AAsset` 做不到（调用前已用 `CanEnumerate` 拦下）；
     *   · 不做 baked/source 伴生裁决。裁决发生在**出包**那台机器上（文件系统后端
     *     扫描时做完才写进清单），随包只留一份结果；这里能扫到目录的场合只有两种
     *     —— 作者机上的未打包目录（本就该由文件系统后端挂载）与临时解包的只读目录
     *     （已裁决过）。真出现同键冲突时 `TryAddStrict` 会拦下并留日志，
     *     不会静默选一个；
     *   · 身份嗅探只能读流，不能用 `ExtractAssetIDFromFile`（容器内没有真路径）。
     */
    bool AssetSourceAndroid::ScanIntoIndex(AssetIndexTable &new_table,const AssetIndexTable *old,
                                           AnsiString *out_error)const
    {
        if(provider==nullptr)
        {
            if(out_error)*out_error="no provider";
            return false;
        }

        new_table.SetHashAlgorithm(kDefaultContentHashAlgorithm);

        // 旧索引按物理路径建表用于身份延续：改名不该换身份。
        UnorderedMap<U8String,AssetID> old_id;

        if(old!=nullptr)
        {
            ManagedArray<AssetIndexEntry> snap;
            old->GetAllEntries(snap);

            for(int i=0;i<snap.GetCount();++i)
            {
                const AssetIndexEntry *e=snap[i];

                if(e!=nullptr&&!e->physical_path.IsEmpty()&&!e->id.IsZero())
                    old_id.Add(e->physical_path,e->id);
            }
        }

        // 待展开的目录队列。U8String 不是平凡可拷贝类型，ValueArray 会 static_assert。
        ManagedArray<U8String> dirs;
        dirs.Create(U8String());    // 容器根

        int scanned=0;

        for(int di=0;di<dirs.GetCount();++di)
        {
            ManagedArray<SourceEntry> entries;

            if(provider->ListDirectory(*dirs[di],entries)<0)
                continue;

            for(int i=0;i<entries.GetCount();++i)
            {
                const SourceEntry *fi=entries[i];

                if(fi->name.IsEmpty()||fi->name.c_str()[0]==u8char('.'))
                    continue;       // `.asset_manifest.toml`、隐藏目录都不是资产

                if(fi->is_directory)
                {
                    dirs.Create(fi->path);
                    continue;
                }

                ++scanned;

                AssetIndexEntry entry;

                if(!DeriveLogical(fi->path,AssetType::Unknown,entry.type,entry.logical_path))
                    continue;       // 不是资产（原始素材、说明文件……）

                entry.physical_path=fi->path;
                entry.size         =fi->size;
                entry.mtime        =fi->mtime;

                AssetID sniffed;

                if(SniffHeaderID(provider,fi->path,sniffed)&&!sniffed.IsZero())
                    entry.id=sniffed;
                else
                {
                    const AssetID *prior=old_id.GetValuePointer(fi->path);

                    entry.id=(prior!=nullptr)?*prior:AssetID::Create();
                }

                AnsiString conflict;

                if(!new_table.TryAddStrict(entry,&conflict))
                {
                    GLogWarning(u8"[AssetSourceAndroid] 录入索引被拦截：%s",conflict.c_str());

                    if(out_error&&out_error->IsEmpty())
                        *out_error=conflict;
                }
            }
        }

        if(new_table.IsEmpty())
        {
            if(out_error)
            {
                *out_error="container scan found no assets (";
                *out_error+=AnsiString::numberOf(scanned);
                *out_error+=" files scanned)";
            }
            return false;
        }

        return true;
    }

    /**
     * 重建索引：清单优先，其次现场枚举。
     *
     * 失败语义是这里的核心 —— 详见头文件「三条分支各自什么时候失败」。
     */
    bool AssetSourceAndroid::RebuildIndex(AnsiString *out_error)
    {
        if(out_error)
            out_error->Clear();

        if(!mount_options.build_index)
        {
            index_table.Clear();
            has_index=false;
            return true;
        }

        if(provider==nullptr)
        {
            if(out_error)*out_error="no blob provider";
            return false;
        }

        AssetIndexTable new_table;
        AssetManifestInfo manifest;
        bool manifest_ok=false;
        bool manifest_broken=false;
        AnsiString manifest_error;

        if(mount_options.load_manifest)
        {
            ValueArray<char> text;
            int64            len=0;

            // 清单是容器根的固定文件名；u8char 可能是 char8_t，故用显式转换而非字面量。
            const U8String name(reinterpret_cast<const u8char *>(kAssetManifestFileName));

            if(provider->Exists(name))
            {
                if(ReadBlobText(provider,name,text,&len)&&len>0)
                {
                    manifest.pack_name=SanitizePackName(GetName());

                    const ManifestLoadResult res=LoadAssetManifestFromText(text.GetData(),
                                                                           static_cast<size_t>(len),
                                                                           new_table,manifest,
                                                                           &manifest_error);

                    if(IsSuccess(res))
                        manifest_ok=true;
                    else
                        manifest_broken=true;     // 文件在，但读不出可用内容
                }
                else
                {
                    manifest_broken=true;
                    manifest_error="manifest present but unreadable";
                }
            }
        }

        if(!manifest_ok)
        {
            if(manifest_broken)
            {
                if(out_error)
                {
                    // 带上「损坏」定性 + 包名 + 底层解析原因：调用方只拿到
                    // manifest_error 时并不知道是清单坏了还是别的环节失败。
                    *out_error=AnsiString("packaged manifest is corrupt: ")+GetName()
                               +AnsiString(": ")+manifest_error;
                }

                GLogError(u8"[AssetSourceAndroid] 随包清单损坏，拒绝挂载 <%s>：%s",
                          GetName().c_str(),manifest_error.c_str());

                // 绝不退化成「现场扫一遍」：那会把出包环节的故障伪装成
                // 「首次挂载」，同时把所有资产的身份重新分配一遍。
                return false;
            }

            if(!provider->CanEnumerate())
            {
                if(out_error)
                    *out_error="no .asset_manifest.toml in the package and this container cannot be "
                               "enumerated; ship the manifest";

                GLogError(u8"[AssetSourceAndroid] <%s> 既无随包清单又不可枚举，拒绝挂载",
                          GetName().c_str());
                return false;
            }

            const AssetIndexTable *prior=has_index?&index_table:nullptr;

            AnsiString scan_error;

            if(!ScanIntoIndex(new_table,prior,&scan_error))
            {
                if(out_error)*out_error=scan_error;
                return false;
            }

            manifest.pack_name=SanitizePackName(GetName());
        }

        if(manifest.pack_name.IsEmpty())
            manifest.pack_name=SanitizePackName(GetName());

        index_table.CopyFrom(new_table);
        has_index=true;

        GLogInfo(u8"[AssetSourceAndroid] 索引就绪: <%s> provider=%s 条目=%d 清单=%d",
                 GetName().c_str(),GetProviderName(),index_table.GetCount(),manifest_ok?1:0);

        return true;
    }

    // ── 挂载入口 ────────────────────────────────────────────────────────────

    AssetSource *CreateSourceByAndroidPackage(const AnsiString &sn,const AssetsSourceMountOptions *options,
                                              AndroidBlobProvider *provider,AnsiString *out_error)
    {
        if(out_error)
            out_error->Clear();

        const AnsiString name=sn.IsEmpty()?AnsiString(GetAssetSourceKindName(AssetSourceKind::AndroidPackage)):sn;

        if(GetSource(name))
        {
            if(out_error)*out_error="source name already registered: "+name;
            return nullptr;
        }

        AnsiString prov_error;

        AndroidBlobProvider *prov=ResolveAndroidProvider(provider,&prov_error);

        if(prov==nullptr)
        {
            if(out_error)*out_error=prov_error;
            return nullptr;
        }

        AssetsSourceMountOptions opts=options?*options:AssetsSourceMountOptions();

        AssetSourceAndroid *src=new AssetSourceAndroid(name,prov,opts);

        // 先建索引再登记：登记之后并发的 `GetSource()` 立刻就能查到，
        // 索引还没建完的那一瞬间「按逻辑路径取资产」会全部落空。
        AnsiString index_error;

        if(!src->RebuildIndex(&index_error))
        {
            if(out_error)
                *out_error=index_error.IsEmpty()?AnsiString("index build failed"):index_error;
            delete src;
            return nullptr;
        }

        if(!RegisterAssetsSource(name,src))
        {
            if(out_error)*out_error="RegisterAssetsSource failed: "+name;
            delete src;
            return nullptr;
        }

        return src;
    }

    bool MountAndroidSystemPathSource(AssetSourceKind kind,const AssetsSourceMountOptions *options,
                                      AnsiString *out_error)
    {
        if(out_error)
            out_error->Clear();

        if(!IsReservedMountSource(kind))
        {
            if(out_error)*out_error="kind is not a mountable system location";
            return false;
        }

        const AnsiString name=AnsiString(GetAssetSourceKindName(kind));

        if(GetSource(name)!=nullptr)
            return true;        // 已挂上（本函数被重入，或用户自己挂了同名）

        if(kind==AssetSourceKind::AndroidPackage)
        {
            return CreateSourceByAndroidPackage(name,options,nullptr,out_error)!=nullptr;
        }

        // ext / data 有真实路径，直接复用文件系统后端：扫目录建索引、写回清单、
        // 增量更新全都白拿。套一层 provider 反而把这些能力弄丢。
        const SystemPathType type=(kind==AssetSourceKind::ExternalStorage)
                                 ?SystemPathType::ExternalAssets
                                 :SystemPathType::AppData;

        if(!IsSystemPathAvailable(type))
        {
            if(out_error)*out_error=AnsiString("system path unavailable for ")+name;
            GLogWarning(u8"[AssetSourceAndroid] <%s> 位置不可用，跳过挂载",name.c_str());
            return false;
        }

        const OSString root=GetSystemPath(type);

        if(root.IsEmpty()||!filesystem::IsDirectory(root.c_str()))
        {
            if(out_error)*out_error=AnsiString("system path is not a directory for ")+name;
            GLogWarning(u8"[AssetSourceAndroid] <%s> 目录不存在，跳过挂载",name.c_str());
            return false;
        }

        AssetsSourceMountOptions opts=options?*options:AssetsSourceMountOptions();

        if(CreateSourceByFilesystem(name,root,false,opts)==nullptr)
        {
            if(out_error)*out_error="CreateSourceByFilesystem failed for "+name;
            return false;
        }

        return true;
    }

    bool AutoMountAndroidSources(AnsiString *out_error)
    {
        if(out_error)
            out_error->Clear();

#if !defined(__ANDROID__)
        if(out_error)*out_error="AutoMountAndroidSources is Android-only";
        return false;
#else
        AnsiString summary;
        bool       all=true;

        const AssetSourceKind kinds[]={AssetSourceKind::AndroidPackage,
                                       AssetSourceKind::ExternalStorage,
                                       AssetSourceKind::AppData};

        for(const AssetSourceKind kind:kinds)
        {
            const AnsiString name=GetAssetSourceKindName(kind);

            // 同名挂载已存在（asset_mount.toml 里手写过，或进程内重复 Init）：
            // 视为成功并跳过。覆盖既有后端会把正在被引用的索引整个换掉，
            // 已发出的资产句柄会指向另一份身份表。
            if(GetSource(name)!=nullptr)
                continue;

            AnsiString error;

            if(!MountAndroidSystemPathSource(kind,nullptr,&error))
            {
                all=false;

                if(!error.IsEmpty())
                {
                    if(!summary.IsEmpty())
                        summary+=AnsiString("; ");
                    summary+=error;
                }
            }
        }

        if(!all&&out_error)
            *out_error=summary;

        return all;
#endif//__ANDROID__
    }

}//namespace hgl::asset
