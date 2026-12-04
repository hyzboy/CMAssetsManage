#pragma once

#include<hgl/asset/AssetSource.h>
#include<hgl/asset/AssetURI.h>
#include<hgl/io/InputStream.h>
#include<hgl/type/String.h>

namespace hgl
{
namespace asset
{
    /**
     * \brief 一个**只读字节容器**：随包资源目录（APK assets）、已解包的只读目录，
     *        或测试里伪造的容器。
     *
     * 为什么要多这一层，而不是让后端直接调 `hgl::filesystem`：
     *   1. APK 内的 `assets/` **没有可用的文件系统路径**。JNI 给的只有
     *      `AAssetManager*`，一切读写必须走 `AAsset_*`，`filesystem::FileExist`
     *      对它一律返回 false —— 所以必须有一条不经过 filesystem 的读取通道；
     *   2. 有了这个接口，Android 后端的**全部逻辑都能在桌面平台上验证**：
     *      测试注入一个目录实现的 provider，跑同一套断言，不需要真机或 NDK。
     *
     * 路径一律是**容器内相对路径**（'/' 分隔，UTF-8，无前后缀斜杠）。
     * 绝对路径与 `..` 必须由实现自己拒绝，不能指望调用方先做 `NormalizePackPath`
     * —— provider 是对外接口，进来什么都有可能。
     */
    class AndroidBlobProvider
    {
    public:
        virtual ~AndroidBlobProvider() = default;

        /// 能否枚举子项。`AAsset` **做不到**（`AAssetDir` 只给文件名，拿不到
        /// 子目录名，无法递归）。做不到就返回 false：索引只能来自随包清单。
        virtual bool CanEnumerate() const { return true; }

        /// 诊断用名字，只进日志。
        virtual const char *GetProviderName() const { return "blob"; }

        virtual bool Exists(const U8String &rel_path) = 0;

        /// 填 `out.name` / `out.size` / `out.mtime` / `out.is_directory`；
        /// 由调用方给出 `out.path`。不存在返回 false。
        virtual bool Stat(const U8String &rel_path, SourceEntry &out) = 0;

        /// 成功返回**新分配**的流，失败返回 nullptr。所有权交给调用方。
        virtual io::InputStream *Open(const U8String &rel_path) = 0;

        /// 列举目录。约定同 `AssetSource::ListDirectory`：
        /// 返回条目数；不支持或不是目录返回 -1。
        virtual int ListDirectory(const U8String &rel_dir, ManagedArray<SourceEntry> &out)
        {
            (void)rel_dir; (void)out;
            return -1;
        }

        /**
         * 造一个指向**同一容器**的新 provider。
         *
         * 为什么必须有：`AssetSourceAndroid` 拥有它拿到的 provider（析构时 delete），
         * 而 provider 往往是全局注入的那一个。若后端直接持有全局对象，卸载资源包
         * 就会把全局对象一起删掉；反过来让全局对象负责删除，又会在后端还活着时
         * 留下悬垂指针。克隆是唯一能让「所有权」和「共享配置」同时成立的办法：
         * 配置（根路径 / `AAssetManager*`）是共享的，句柄是各一份的。
         *
         * 两种实现都很便宜：不持有打开的文件，不读盘。失败返回 nullptr。
         */
        virtual AndroidBlobProvider *Clone()const = 0;
    };//class AndroidBlobProvider

    /**
     * 设置 `apk` 模式使用的容器。**接管**旧 provider 的生命周期
     * （与 `RegisterAssetsSource` 的约定一致：注册即交出所有权）。
     *
     * 传 nullptr = 撤销注入，回到平台默认实现（Android 上是 `AAsset`，
     * 其它平台上是「没有默认实现」→ 建 `apk` 后端会明确失败）。
     *
     * 必须在**任何挂载之前**调用。挂载时后端拿到的是这里的 `Clone()`，
     * 不是这个对象本身 —— 所以卸载资源包不会把全局注入删掉，
     * 之后再换注入也不会让已建好的后端指向另一个容器。
     */
    void SetAndroidBlobProvider(AndroidBlobProvider *provider);

    /// 当前生效的注入 provider（无人注入时为 nullptr）。
    AndroidBlobProvider *GetAndroidBlobProvider();

    /**
     * 存下 `AAssetManager*`（以 `void*` 传，避免把头文件绑上 NDK 头）。
     * 只在 Android 上有意义；其它平台调用它不会失败，但也不会有任何效果。
     */
    void SetAndroidAssetManager(void *asset_manager);

    void *GetAndroidAssetManager();

    /// 目录实现的 provider（跨平台）：把磁盘上一个只读目录当成容器。
    /// 用途有二：测试里替代 `AAsset`；以及「APK 资源被提前解包到某目录」的部署。
    /// 所有权交给调用方（通常直接传给 `SetAndroidBlobProvider`）。
    AndroidBlobProvider *CreateDirectoryBlobProvider(const OSString &root);

    /**
     * \brief 只读后端：从 `AndroidBlobProvider` 供字节，身份/类型一律来自清单索引。
     *
     * 与 `AssetsSourceFilesytem` 的分工是**位置透明**这句话的两半：
     * 目录有路径可拼，包内没有。没有索引时这个后端只能按「包内物理相对路径」
     * 供字节 —— `geo:apk:models/hero.geo.toml` 这种写法能用，但按 ID 取、
     * 按 (类型, 逻辑路径) 取、`ResolvePath`、流送系统的整条查找链全部失效。
     * 随包发布时必须带清单，否则等于把上层接口拆掉一半。
     *
     * `build_index` 在这里的含义也随之变了（`AssetSource` 基类的原话是
     * 「由后端自行解释」）：不是「扫一遍目录」，而是
     *   · `load_manifest` 开 ⇒ 读容器根的 `.asset_manifest.toml`（首选，也是唯一可靠来源）；
     *   · 清单**不存在**、且 provider 可枚举 ⇒ 现场扫一遍（只有目录型 provider 做得到）；
     *   · 清单**存在但坏了**（解析失败 / 版本过新 / IO 错误）⇒ 挂载**失败**，
     *     绝不静默改走扫描：那会把「出包时清单写坏了」这个真故障伪装成
     *     「一切正常，只是身份重新分配了一遍」—— 引用断链要等到运行时才暴露，
     *     那时已经查不出是谁改的；
     *   · 清单不存在且 provider 不可枚举（`AAsset`）⇒ 同样**失败**并说明
     *     「请随包发布 `.asset_manifest.toml`」，而不是挂一个空包让上层全部落空。
     */
    class AssetSourceAndroid:public AssetSource
    {
        AndroidBlobProvider     *provider;      ///<本对象持有并负责删除
        AssetIndexTable          index_table;
        bool                     has_index;
        AssetsSourceMountOptions mount_options;

        AssetSourceAndroid(const AssetSourceAndroid&) = delete;
        AssetSourceAndroid &operator = (const AssetSourceAndroid&) = delete;

        /// 规范化并拦截越界路径（`..` / 绝对路径）。空串 = 容器根，直接放过。
        static bool Normalize(const U8String &path,U8String &out);

        /// 只读查索引（按逻辑路径，忽略类型）。找不到返回 false。
        bool FindIndexedEntry(const U8String &norm,AssetIndexEntry &out)const;

        /// 现场枚举容器建索引（仅 provider 可枚举时调用）。
        bool ScanIntoIndex(AssetIndexTable &out,const AssetIndexTable *old,
                           AnsiString *out_error)const;

    public:
        /**
         * @param sn      挂载名；`apk` 模式用保留名 `"apk"`（见 `IsReservedMountName`）
         * @param prov    容器；**不得为 nullptr**，所有权交给本对象
         * @param options 挂载选项；`save_manifest` 会被强制关掉（包内不可写）
         */
        AssetSourceAndroid(const AnsiString &sn,AndroidBlobProvider *prov,
                           const AssetsSourceMountOptions &options = AssetsSourceMountOptions());

        ~AssetSourceAndroid() override;

        bool IsReadOnly()const { return true;  }

        bool hasAnonymousAccess()const override { return false; }
        bool hasNameAccess()const override      { return true;  }
        bool hasIDAccess()const override        { return has_index; }
        bool hasPositionAccess()const override  { return false; }

        /// 容器名，仅供日志与诊断面板。
        const char *GetProviderName()const;

        bool Exists(const U8String &path)const override;
        bool Stat(const U8String &path, SourceEntry &out)const override;
        io::InputStream *Open(const U8String &path) override;
        int  ListDirectory(const U8String &path,ManagedArray<SourceEntry> &out)const override;

        bool HasIndexTable()const override { return has_index; }
        const AssetIndexTable *GetIndexTable()const override
        {
            return has_index ? &index_table : nullptr;
        }

        /**
         * 保存清单：包内没有可写的地方，**一律失败**。
         *
         * 基类没有这个虚函数（清单写回是文件系统后端与离线工具的事），
         * 所以这里不是 override，而是一个显式挡住误用的入口：调用方能拿到
         * 一个 `out_error`，而不是发现「保存成功了但文件没变」。
         */
        bool SaveManifest(AnsiString *out_error = nullptr);

        bool RebuildIndex(AnsiString *out_error = nullptr) override;
    };//class AssetSourceAndroid

    /**
     * 建 `apk` 后端：挂载名 = `AssetSourceKind::AndroidPackage` 的保留名，只读。
     *
     * provider 的解析顺序：本次传入 → 已注入 → 平台默认（Android = `AAsset`，
     * 需要先前调过 `SetAndroidAssetManager`；其它平台 = 无）。都拿不到则返回
     * nullptr 并在 `out_error` 里说清缺了哪一步。
     *
     * 与 `CreateSourceByFilesystem` 一样：先建索引再登记，登记即拥有该对象；
     * 同名已存在 ⇒ 返回 nullptr（不覆盖，让调用方决定）。
     *
     * @param sn        挂载名；空则用保留名 `"apk"`
     * @param options   挂载选项（可空 = 默认）
     * @param provider  指定容器（可空 = 按上面的顺序找）；所有权交出
     * @param out_error 失败原因（可选）
     */
    AssetSource *CreateSourceByAndroidPackage(const AnsiString &sn = AnsiString(),
                                              const AssetsSourceMountOptions *options = nullptr,
                                              AndroidBlobProvider *provider = nullptr,
                                              AnsiString *out_error = nullptr);

    /**
     * 按 `SystemPath` 挂一个 Android 位置资源包（跨平台函数）。
     *
     * - `AndroidPackage` ⇒ `AssetSourceAndroid`（上面的只读后端）；
     * - `ExternalStorage` ⇒ `SystemPathType::ExternalAssets` 的**文件系统**后端；
     * - `AppData`         ⇒ `SystemPathType::AppData` 的**文件系统**后端。
     *
     * 为什么后两个走文件系统后端而不是也套一层 provider：那里**有真路径**，
     * 文件系统后端能扫目录建索引、能写回清单、能增量更新 —— 换成 provider
     * 反而把这些能力弄丢了。「一统访问方式」统一的是 URI 拼写与查找入口，
     * 不是硬把所有位置塞进同一段代码。
     *
     * 用 `kind` 当键，URI 才能写成 `geo:ext:...` 而不用操心挂载名。
     *
     * @return 成功（或已按预期被用户接管）返回 true。根路径为空 / 不可用 /
     *         后端建不起来 ⇒ 跳过 + 告警并返回 false；`out_error` 给出原因。
     */
    bool MountAndroidSystemPathSource(AssetSourceKind kind,
                                      const AssetsSourceMountOptions *options = nullptr,
                                      AnsiString *out_error = nullptr);

    /**
     * 一次性挂上三个 Android 位置（`apk` / `ext` / `data`），**幂等**。
     *
     * 幂等在这里不是客气：启动路径可能被重入（Activity 重建、服务重启），
     * 而 `RegisterAssetsSource` 拒绝重名。若第二次直接失败，日志里会冒出一个
     * 看着像真故障的错误。因此：名字已被占用 ⇒ 检查它是不是我们挂的，
     * 是则视为成功跳过，不是（用户自己占了 `apk` 这个名字）⇒ **让用户的优先**，
     * 告警后跳过，绝不越权替换。
     *
     * 非 Android 平台会直接跳过（返回 false 并说明原因），不影响现有构建。
     *
     * @param out_error 汇总失败原因（可选）
     * @return 三个位置**都**已就位才返回 true
     */
    bool AutoMountAndroidSources(AnsiString *out_error = nullptr);
}//namespace asset
}//namespace hgl
