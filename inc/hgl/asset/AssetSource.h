#pragma once

#include<hgl/type/String.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/asset/AssetIndex.h>

namespace hgl
{
    namespace io
    {
        class InputStream;
    }//namespace io

    namespace asset
    {
        /**
         * 资产索引方法
         */
        enum class AssetIndexType
        {
            Unknow=0,                   ///<未知类型
            ID,                         ///<ID
            Name,                       ///<字符串名称

            ENUM_CLASS_RANGE(ID,Name)
        };//enum class AssetIndexType

        /**
         * 包裹内一项的元信息。
         *
         * 目录后端与打包文件后端都必须能填出这个结构 —— 这是「把目录包裹换成真实
         * 包裹文件时上层零改动」的前提。缺失任何一项（尤其是 `mtime` 与 `is_directory`）
         * 都会让调用方重新退回去直接摸 filesystem。
         */
        struct SourceEntry
        {
            U8String    name;                       ///<单段名称（不含路径）
            U8String    path;                       ///<包裹内相对路径（'/' 分隔）
            uint64      size        = 0;            ///<字节数；目录为 0
            uint64      mtime       = 0;            ///<最后修改时间；后端不支持时为 0
            bool        is_directory = false;       ///<是否目录
        };//struct SourceEntry

        /**
         * 规范化包裹内路径。
         *
         * 规则：
         *   · `\` 与 `/` 一律视为分隔符，输出统一用 `/`；
         *   · 合并连续分隔符，忽略 `.` 段；
         *   · **拒绝** `..` 段（不允许越出挂载根）；
         *   · **拒绝**以 `/` / `\` 开头的绝对路径与 `C:` 形态的盘符路径；
         *   · 拒绝空路径与只由分隔符组成的路径。
         *
         * 刻意**不**做大小写折叠：目录后端在 Windows 上需要折叠，打包文件后端则
         * 取决于包内索引的构建方式，这属于后端自己的查表键策略（目录后端实现里
         * 复用 `MakeLoadedFileKey` 的口径）。
         *
         * @param in  原始包裹内路径（UTF-8）
         * @param out 规范化结果；失败时被清空
         * @return 规范化成功返回 true
         */
        bool NormalizePackPath(const U8String &in,U8String &out);

        /**
         * 资产来源
         *
         * ## 与 `AssetURI` 的分工
         *
         * `AssetSource` 是**可插拔的 IO 后端**：给定短名 `sn`（如 `u8"res"`）与一个根，
         * 回答「字节流从哪来、能不能匿名/按名/按 ID/按位置取」。
         * `AssetURI`（`<hgl/asset/AssetURI.h>`）是**定位语法**：把
         * `<type>:pack(<name>):<target>` 拆成 `type` / `pack_name` / `target` 三段并归类。
         *
         * 二者是对偶而非重叠：`AssetURI::pack_name` 只是一段短名字符串，`AssetSource`
         * 是这个短名背后的实现。解析 URI 一律走 `AssetURI::Parse`，**不要在这里重复解析**。
         *
         * ## 位置透明：目录 / 打包文件只换实现类
         *
         * `CreateSourceByFilesystem` 产出的是「目录包裹」；将来产出「真实包裹文件」
         * 的后端只需实现同一组虚函数。因此 **loader 不得直接调用
         * `filesystem::FileExist` / `FileCanRead`**，一律走
         * `<hgl/asset/AssetStream.h>` 的 `OpenAssetStream()`，否则切换后端时会漏掉
         * 一批绕过包裹的读盘路径。
         *
         * ## 线程约定
         *
         * 挂载表（`RegisterAssetsSource` / `GetSource`）受读写锁保护，可在任意线程
         * 查找；但 `AssetSource` 实例本身的方法是否线程安全由各后端自行声明。
         */
        class AssetSource
        {
            AnsiString uri_short_name;

        public:

            /// 挂载名（`pack(<name>)` 括号里的那段）。限定 ASCII 标识符，
            /// 因此用 `AnsiString` 而非 `U8String` —— 与 `AssetURI::pack_name` 同型。
            const AnsiString &GetName()const{return uri_short_name;}

        public:

            explicit AssetSource(const AnsiString &);
            virtual ~AssetSource();

            virtual bool hasAnonymousAccess ()const{return false;}
            virtual bool hasNameAccess      ()const{return false;}
            virtual bool hasIDAccess        ()const{return false;}
            virtual bool hasPositionAccess  ()const{return false;}

        public:     // 能力契约：目录后端与打包文件后端必须给出同样的语义

            /// 包裹内是否存在该路径。默认返回 false（后端未实现该能力）。
            virtual bool Exists(const U8String &path)const;

            /// 取一项的元信息。默认返回 false。
            virtual bool Stat(const U8String &path,SourceEntry &out)const;

            /**
             * 打开包裹内文件的只读字节流。
             *
             * @return 调用方负责 delete；失败返回 nullptr
             */
            virtual io::InputStream *Open(const U8String &path);

            /**
             * 列出目录下的直接子项（不递归）。
             *
             * @param path 包裹内目录路径；空串表示挂载根
             * @param out  追加写入（不清空调用方已有内容）
             * @return 新增的项数；后端不支持列举时返回 -1
             *
             * **打包文件后端必须实现**：包内索引表要能回答「这个目录下有什么」，
             * 否则将来从目录切到包文件时，任何依赖枚举的调用点都会失效。
             */
            virtual int ListDirectory(const U8String &path,ManagedArray<SourceEntry> &out)const;

        public:

            /// 由当前来源派生子来源（例如把包内的某个子目录单独挂载）。默认不支持。
            virtual AssetSource *       CreateSubSource (const U8String &){return nullptr;}

        public:     // ── 索引能力契约 ──────────────────────────────────────────────
                    //
                    // 「按路径摸磁盘」与「按索引取资产」是两条不同的通道，绝不互相兜底：
                    // 索引未命中的逻辑路径就是**不存在**，不做任何后缀试探。这条纪律是
                    // 「开发期目录包裹」与「发行期打包文件」行为一致的唯一保证。

            /// 本后端是否维护索引表（目录后端扫描构建，打包后端读包头）。
            virtual bool HasIndexTable()const{return GetIndexTable()!=nullptr;}

            /// 索引表只读视图；不维护索引的后端返回 nullptr。
            virtual const AssetIndexTable *GetIndexTable()const{return nullptr;}

            // ── 内存探索查询：默认转发索引表 ────────────────────────────────
            //
            // 上层（模型自装配、关卡加载、烘焙/预热子系统）只面向这组接口探索
            // 资产，不碰 OS 文件系统 —— 目录包裹与将来的单归档包（`.pak`）走
            // 同一条代码路径。后端若有更廉价的实现（包内目录表直查）可覆写。

            /// 按类型收集条目（`Unknown` 返回 0）。语义见 `AssetIndexTable::GetEntriesByType`。
            virtual int GetEntriesByType(AssetType type, ManagedArray<AssetIndexEntry> &out)const
            {
                const AssetIndexTable *table = GetIndexTable();
                return table ? table->GetEntriesByType(type, out) : 0;
            }

            /// 逻辑目录探索。语义见 `AssetIndexTable::FindInDirectory`。
            virtual int FindInDirectory(const U8String &logical_dir,
                                        AssetType type,
                                        ManagedArray<AssetIndexEntry> &out,
                                        bool recursive = false)const
            {
                const AssetIndexTable *table = GetIndexTable();
                return table ? table->FindInDirectory(logical_dir, type, out, recursive) : 0;
            }

            /// 伴生族前缀检索。语义见 `AssetIndexTable::FindByPathPrefix`。
            virtual int FindByPathPrefix(const U8String &logical_prefix,
                                         AssetType type,
                                         ManagedArray<AssetIndexEntry> &out)const
            {
                const AssetIndexTable *table = GetIndexTable();
                return table ? table->FindByPathPrefix(logical_prefix, type, out) : 0;
            }

            /**
             * 重建索引。
             *
             * 目录后端：重新递归扫描并与 `.asset_manifest.toml` 对拍；
             * 打包后端：重读包头索引。默认不支持。
             */
            virtual bool RebuildIndex(AnsiString */*out_error*/=nullptr){return false;}

            /// 按身份判断存在性（只查索引，不碰磁盘）。
            virtual bool Exists(const AssetID &id)const;

            /// 按逻辑位置判断存在性（只查索引，不碰磁盘）。
            virtual bool Exists(AssetType type,const U8String &logical_path)const;

            /// 按身份打开字节流。
            virtual io::InputStream *Open(const AssetID &id);

            /// 按逻辑位置打开字节流。
            virtual io::InputStream *Open(AssetType type,const U8String &logical_path);

            /// 身份 → 包内物理相对路径。
            virtual bool ResolvePath(const AssetID &id,U8String &out_path)const;

            /// 逻辑位置 → 包内物理相对路径。
            virtual bool ResolvePath(AssetType type,const U8String &logical_path,U8String &out_path)const;

            /**
             * 挂载根对应的「磁盘上真实目录」，仅在存在时有意义。
             *
             * 目录型后端（文件系统包裹、Android 的 ext / data 段）返回 true 并给出根路径，
             * 调用方据此把包内相对路径拼成物理路径（读原始素材、写中间产物等）。
             * 容器型后端（APK 内的 assets、归档包裹）没有对应目录，返回 false ——
             * 这类来源只能通过 Open / ResolvePath 走索引，不能拼路径。
             */
            virtual bool GetPhysicalRoot(OSString &/*out_root*/)const{return false;}
        };//class AssetSource

        /**
         * 登记来源。`src` 的 `GetName()` 必须等于 `name`，且同名不能重复登记。
         * 登记表接管 `src` 的生命周期（注销时 delete）。
         */
        bool            RegisterAssetsSource   (const AnsiString &name,AssetSource *src);

        /// 注销并 delete 该来源。找不到返回 false。
        bool            UnregisterAssetsSource (const AnsiString &name);

        /// 按挂载名查找（线程安全）。未挂载返回 nullptr。
        AssetSource *   GetSource              (const AnsiString &uri_short_name);

        /// 当前已挂载的来源数（线程安全）。
        int             GetSourceCount         ();

        /**
         * 快照当前全部挂载名（线程安全）。
         *
         * 只给名字，不给 `AssetSource*`：调用方拿到裸指针后很可能越过挂载表去缓存
         * 后端实例，而后端随时可能被 `UnregisterAssetsSource` / `ClearAssetsSource`
         * delete 掉。需要实例时请紧接着用 `GetSource(name)`。
         *
         * @param out 追加写入（不清空调用方已有内容）
         * @return 写入的项数（= 调用瞬间的 `GetSourceCount()`）
         */
        int             GetAssetsSourceNames   (ManagedArray<AnsiString> &out);

        /**
         * `name` 是否为平台保留挂载名（`apk` / `ext` / `data`，大小写不敏感）。
         *
         * 这三个名字由 URI 的固定来源段隐含（见 `IsReservedMountSource`），根路径
         * 由平台决定。**用户自定义挂载不应占用它们** —— 占用了也只会让两种写法
         * 指向同一个后端，徒增困惑；GUI 与挂载表加载处据此给出提示。
         */
        bool            IsReservedMountName    (const AnsiString &name);

        /// 清空登记表并 delete 全部来源（主要给测试用）。
        void            ClearAssetsSource      ();

        /**
         * 目录包裹的挂载选项。
         *
         * 全部缺省开启：**正因为它省掉的是「每次启动都去试探磁盘」**，
         * 关掉就等于退回「按路径摸文件」的旧行为，只能用于特殊场合
         * （例如挂载一个只存放原始素材、没有 `.asset_manifest.toml` 的目录）。
         */
        struct AssetsSourceMountOptions
        {
            /// 递归扫描目录并建立索引表。
            bool build_index   = true;

            /// 扫描前先读 `<root>/.asset_manifest.toml`（不存在视为空清单）。
            bool load_manifest = true;

            /// 索引与清单不一致时回写清单。
            bool save_manifest = true;
        };//struct AssetsSourceMountOptions

        /**
         * 创建一个「目录包裹」并登记为 `sn`（缺省选项：建索引 + 读写清单）。
         *
         * @param sn         挂载名（对应 `pack(<name>)`）
         * @param pathname   真实目录；必须是已存在的目录
         * @param only_read  是否只读（当前仅作为元信息保留，写入能力尚未开放）
         * @return 成功返回已登记的来源；`sn` 已存在或路径无效时返回 nullptr
         */
        AssetSource *CreateSourceByFilesystem(const AnsiString &sn,const OSString &pathname,const bool only_read);

        /// 带挂载选项的版本。
        AssetSource *CreateSourceByFilesystem(const AnsiString &sn,const OSString &pathname,const bool only_read,
                                              const AssetsSourceMountOptions &options);
    }//namespace asset
}//namespace hgl
