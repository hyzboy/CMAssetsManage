#pragma once

#include<hgl/type/String.h>
#include<hgl/type/EnumUtil.h>
#include<hgl/asset/AssetID.h>

namespace hgl::asset
{
    /**
     * 资产类型。对应 URI 的**第一段**：`geo:builtin:cube` 里的 `geo`。
     *
     * 每新增一种 `AssetObject` 派生类型，就在这里加一个枚举值 + 在
     * `AssetTypeTable` 里加一行 —— 名字 / 解析 / 反查三个方向全部由那张表派生，
     * 不得再写第二份拼写。
     */
    enum class AssetType : uint8
    {
        Unknown = 0,
        Geometry,           ///<`geo`   —— 几何资产（`GeometryAsset`）
        Texture,            ///<`tex`   —— 纹理资产（`TextureAsset`，内部仍由 `TextureURI` 解析）
        MaterialRecipe,     ///<`rcp`   —— 材质配方（`MaterialRecipeAsset`）
        Primitive,          ///<`prim`  —— 图元资产（`PrimitiveAsset`）
        Model,              ///<`model` —— 模型资产（.model 包）
        MaterialData,       ///<`mtldata`—— 材质数据块（`MaterialDataBlockAsset`）
        Environment,        ///<`env`   —— 环境配置（`EnvironmentAsset`）
        Skeleton,           ///<`skel`  —— 骨架资产（`.skeleton` MiniPack）
        Animation,          ///<`anim`  —— 动画片段资产（`.anim` MiniPack）
        TextureArray,       ///<`texarray` —— 有序纹理层组成的 2D 数组资产
        Impostor,           ///<`imp`      —— 预烘焙 Impostor 资产（`.impostor.toml` / `.imp.fb`）

        ENUM_CLASS_RANGE(Geometry, Impostor)
    };

    /**
     * 资产来源。对应 URI 的**第二段**：`geo:builtin:cube` 里的 `builtin`。
     *
     * 语义是「这份资产的数据从哪来」，不是「怎么读」：`File` 只说明存在磁盘文件，
     * 具体是 TOML / FlatBuffers / 二进制由各类型自己的注册器决定。
     */
    /**
     * 资产来源。对应 URI 的**第二段**。
     *
     * ## 后三个来源段（`apk` / `ext` / `data`）与 `pack(<name>)` 的关系
     *
     * `pack(<name>)` 是**通用**的挂载表写法，挂载名由用户自定义；后三者是
     * 「平台资源目录」这一类来源的**固定拼写糖**：它们同样经挂载表定位，
     * 只是名字与根路径都由平台决定，写 URI 的人不需要（也不该）知道那台设备上
     * 的绝对路径。因此解析这三个段时，`AssetURI::pack_name` 会被填成对应的
     * **保留挂载名**（`apk` / `ext` / `data`），所有已在读 `pack_name` 的
     * 代码无需改动即可查到后端；差别只在来源段的拼写形态：
     *
     * ```
     *   geo:pack(res):models/hero   —— 自定义挂载名，带 pack() 包裹语法
     *   geo:apk:assets/models/hero  —— 安装包内只读资源（Android AAsset）
     *   geo:ext:ULRE/res/x.geo.toml —— 外部存储（可热更、可写）
     *   geo:data:save/x.geo.toml    —— 应用私有可写目录（下载 / 补丁）
     * ```
     *
     * 刻意**不**写成 `pack(apk)`：那会让「平台目录」看起来像用户可改名的挂载，
     * 也就无法在解析期判定它的语义。
     */
    enum class AssetSourceKind : uint8
    {
        Unknown = 0,
        Builtin,            ///<`builtin` —— 引擎内建参数化数据，不读盘
        File,               ///<`file`    —— 磁盘文件
        RenderTarget,       ///<`rt`      —— 渲染目标附件（仅纹理）
        Pack,               ///<`pack(<name>)` —— 经挂载表定位的包裹（目录 / 打包文件）

        ///`apk` —— 安装包内只读资源。Android 上是 AAssetManager 的 `assets/`；
        ///         非 Android 平台由应用把它指向随包发布的只读资源目录。
        AndroidPackage,

        ///`ext` —— 外部存储 / 随包解压出来的资源目录（默认 `SystemPathType::ExternalAssets`）。
        ExternalStorage,

        ///`data` —— 应用私有可写目录，热更与下载内容落这里（默认 `SystemPathType::AppData`）。
        AppData,

        ENUM_CLASS_RANGE(Builtin, AppData)
    };

    /**
     * 该来源段是否「保留挂载名 = 来源段拼写」（即 `apk` / `ext` / `data`）。
     *
     * 命中时 `AssetURI::Parse` 会把 `pack_name` 填成这个名字；`Pack` 不在其列
     * （它的挂载名来自 `pack(<name>)` 的参数）。
     */
    bool IsReservedMountSource(AssetSourceKind kind);

    /**
     * 解析 `pack(<name>)` 来源段。
     *
     * 拼写规则（刻意保守，避免与未来语法冲突）：
     *   · 大小写不敏感的前缀 `pack(` 与后缀 `)`；
     *   · 中间是 1..32 个 `[A-Za-z0-9_-]`，不允许嵌套括号、冒号与路径分隔符；
     *   · 名字保留原拼写（大小写敏感），由挂载表决定是否已挂载。
     *
     * `pack` 本身**不**进入 `AssetSourceKindTable`：单独一段 `pack` 不是合法的
     * 来源段，只有完整的 `pack(name)` 才是。这样 `geo:pack:foo` 会落回
     * 「整段当 target」的旧行为，不会被误判成包裹。
     *
     * @param segment  来源段原文（`<type>:` 与下一个 `:` 之间的部分）
     * @param out_name 成功时写出包裹名
     * @return 是合法 `pack(name)` 段时返回 true
     */
    bool ParsePackSegment(const AnsiString &segment, AnsiString &out_name);

    /// 由包裹名拼出来源段文本（`pack(<name>)`）；名字非法时返回空串。
    AnsiString MakePackSegment(const AnsiString &name);

    struct AssetTypeDesc
    {
        AssetType       type;
        const char     *name;       ///<URI 类型段（小写，唯一拼写）
        const char     *label;      ///<人类可读名（日志/诊断用）
    };

    /// 类型拼写表唯一真源：名字 / 解析 / 反查全部从这里派生。
    inline constexpr AssetTypeDesc AssetTypeTable[] =
    {
        { AssetType::Geometry,       "geo",   "geometry"        },
        { AssetType::Texture,        "tex",   "texture"         },
        { AssetType::MaterialRecipe, "rcp",   "material_recipe" },
        { AssetType::Primitive,      "prim",  "primitive"       },
        { AssetType::Model,          "model", "model"           },
        { AssetType::MaterialData,   "mtldata", "material_data"  },
        { AssetType::Environment,    "env",     "environment"    },
        { AssetType::Skeleton,       "skel",    "skeleton"       },
        { AssetType::Animation,      "anim",    "animation"      },
        { AssetType::TextureArray,   "texarray", "texture_array"  },
        { AssetType::Impostor,       "imp",      "impostor"       },
    };

    struct AssetSourceKindDesc
    {
        AssetSourceKind  kind;
        const char      *name;      ///<URI 来源段（小写，唯一拼写）
    };

    /// 来源拼写表唯一真源。
    inline constexpr AssetSourceKindDesc AssetSourceKindTable[] =
    {
        { AssetSourceKind::Builtin,          "builtin" },
        { AssetSourceKind::File,             "file"    },
        { AssetSourceKind::RenderTarget,     "rt"      },
        { AssetSourceKind::AndroidPackage,   "apk"     },
        { AssetSourceKind::ExternalStorage,  "ext"     },
        { AssetSourceKind::AppData,          "data"    },
    };
    const char     *GetAssetTypeName(AssetType type);
    const char     *GetAssetTypeLabel(AssetType type);
    AssetType       ParseAssetType(const char *name);
    AssetType       ParseAssetType(const AnsiString &name);

    const char     *GetAssetSourceKindName(AssetSourceKind kind);
    AssetSourceKind ParseAssetSourceKind(const char *name);
    AssetSourceKind ParseAssetSourceKind(const AnsiString &name);

    /**
     * 统一资产 URI。
     *
     * ## 语法
     *
     * ```
     * <type> : <source> : <target>      // 完整形式
     * <type> :            <target>      // 省略来源，由消费方按类型推导
     *         : <source> : <target>      // 省略类型，由调用方的 default_type 补齐
     *                     <target>      // 裸定位串，等价于只填 default_type
     * ```
     *
     * 例子：
     * - `geo:builtin:cube`                      —— 内建立方体预设
     * - `geo:file:res/geo/unit_cube.geo.toml`   —— 几何资产文件
     * - `geo:@cube` / `geo:cube`                —— 省略来源（历史写法 `geo:@<name>` 原样兼容）
     * - `tex:file:res/image/brick.tex`          —— 纹理文件
     * - `tex:rt:Offscreen:color0`               —— 渲染目标附件
     * - `rcp:@Lit`                              —— 材质配方（省略来源）
     * - `geo:pack(res):geo/unit_cube.geo.toml`  —— 经挂载包裹 `res` 定位（物理路径写法）
     * - `geo:pack(res):models/hero`             —— **首选**：逻辑路径，无扩展名
     * - `geo:pack(res):id:0190f2c1…`            —— 按身份寻址，与路径层次完全无关
     * - `pack(res):models/hero`                 —— 省略类型（由 `default_type` 补齐）
     * - `geo:apk:models/hero`                   —— 安装包内只读资源（挂载名固定 `apk`）
     * - `geo:ext:ULRE/res/models/hero`          —— 外部存储目录（挂载名固定 `ext`）
     * - `geo:data:patch/models/hero`            —— 应用私有可写目录（挂载名固定 `data`）
     * - `foo:file:bar.dat`                      —— 未注册类型（`type` 保持 `Unknown`，`type_name` 留原拼写）
     *
     * `apk` / `ext` / `data` 三段与 `pack(<name>)` 走**同一套**挂载表定位逻辑，
     * 只是挂载名由平台保留、根路径由平台决定；见 `AssetSourceKind` 的说明与
     * `IsMounted()`。
     *
     * ## 为什么包裹里的定位段**不该**带扩展名
     *
     * `target` 里的 `.geo.toml` 是**物理编码格式**，不是资产名。写死它意味着：
     *   · 发行期把 TOML 换成 FlatBuffers，所有引用该资产的场景与材质都要重写；
     *   · 上层被迫知道「这个资产盘上是文本还是二进制」，而这本该是实现细节。
     *
     * 因此包裹定位段的首选形态是无扩展名的逻辑路径（`models/hero`），
     * 类型由第一段声明，格式由索引表给出。带扩展名的写法仍然能解析 ——
     * 它在包裹分支里会被推导成同一个逻辑路径，属于历史写法的兼容。
     *
     * ## 按身份寻址
     *
     * `id:<32 位十六进制>` 直接指向资产身份，绕过路径层次。它存在的理由是
     * **重命名/挪目录不该影响引用**：跨资产引用一律记身份，只有在人需要
     * 「看/写某个具体文件」时才用逻辑路径。判据刻意收窄到定长 35 字符
     * （见 `ParseAssetIDTarget`），一个叫 `id:xxx` 的目录不会被误判。
     *
     * ## 与 `TextureURI` 的关系
     *
     * `file:<path>` / `rt:<target>[:<attachment>]` 在这里**天然落在「省略类型」这一支**：
     * 首段 `file` / `rt` 不是资产类型，而是来源，于是被识别成「来源段」，
     * 类型留给调用方的 `default_type`（纹理侧传 `AssetType::Texture`）。
     * 因此老的纹理 URI 文本无需改写即可被本解析器读懂；
     * `hgl::scene` 侧另有 `ToAssetURI` / `FromAssetURI` 做 `TextureURI` 往返。
     *
     * ## 分隔符规则
     *
     * 只看**前两个**冒号：类型段与来源段都是不含冒号的短标识符，第三段（`target`）
     * 一律整段保留。这样 `geo:file:C:\a\b.toml` 与 `tex:rt:A:B:color0` 都不需要
     * 额外特判 —— 盘符与 RT 名里的冒号自动归入 `target`。
     */
    struct AssetURI
    {
        AssetType       type   = AssetType::Unknown;
        AssetSourceKind source = AssetSourceKind::Unknown;

        AnsiString      type_name;      ///<类型段原拼写（未注册类型时保留，供降级诊断）
        AnsiString      source_name;    ///<来源段原拼写

        /**
         * 挂载名：`pack(<name>)` 括号里那段，或 `apk` / `ext` / `data` 的保留名。
         *
         * 只有 `IsMounted()` 为真时非空。挂载表按这个名字查找真实后端，
         * **target 只是挂载根之下的相对路径**。
         */
        AnsiString      pack_name;

        OSString        target;         ///<定位段：预设名 / 文件路径 / 包裹内相对路径 / 渲染目标名
        OSString        raw;            ///<原始输入

        bool IsValid   ()const{return !target.IsEmpty();}
        bool HasType   ()const{return type  !=AssetType::Unknown;}
        bool HasSource ()const{return source!=AssetSourceKind::Unknown;}
        bool IsBuiltin ()const{return source==AssetSourceKind::Builtin;}
        bool IsFile    ()const{return source==AssetSourceKind::File;}
        bool IsPack    ()const{return source==AssetSourceKind::Pack&&!pack_name.IsEmpty();}

        /**
         * 是否「经挂载表定位」的 URI。
         *
         * = `pack(<name>)` ∪ `apk` ∪ `ext` ∪ `data`。这四类的共同点是完全一样的：
         * 拿 `pack_name` 去挂载表查后端，再由后端回答字节流，URI 的 target 段
         * 都是挂载根之下的相对路径。
         *
         * **新代码一律用本判据，不要用 `IsPack()`**：`IsPack()` 只认真正的
         * `pack(<name>)` 语法（语义保持不变，以免已有依赖它的历史行为被悄悄改写），
         * 用它做「要不要走挂载表」的分流会让 `geo:apk:` 之类的 URI 漏到
         * 「按物理路径拼盘」那条路上去 —— 那正是本套 URI 想消灭的行为。
         */
        bool IsMounted ()const{return !pack_name.IsEmpty()
            &&(source==AssetSourceKind::Pack
              ||source==AssetSourceKind::AndroidPackage
              ||source==AssetSourceKind::ExternalStorage
              ||source==AssetSourceKind::AppData);}

        /// 定位段是否是「按身份寻址」（`id:<32 hex>`）。
        bool IsIDTarget()const;

        /**
         * 取出身份寻址里的那份身份。
         *
         * @return 定位段不是合法 `id:<32 hex>` 时返回 false，`out` 置零
         */
        bool GetIDTarget(AssetID &out)const;

        /// 规范化文本（用于日志与去重键）。省略的段不会被补上，保持「写什么回什么」。
        OSString ToString()const;

        /**
         * 解析 URI。
         *
         * @param uri          待解析文本
         * @param default_type 输入里没有类型段时补上的类型；`Unknown` 表示不做补齐
         *                     （此时结果的 `type` 保持 `Unknown`，`target` 保留全串）。
         */
        static AssetURI Parse(const OSString &uri,AssetType default_type=AssetType::Unknown);

        /// 按段拼出 URI 文本；`type` / `source` 为 `Unknown` 时对应段被省略。
        static OSString MakeAssetURI(AssetType type,AssetSourceKind source,const OSString &target);

        /**
         * 按段拼出**包裹** URI 文本：`<type>:pack(<name>):<target>`。
         * `type` 为 `Unknown` 时省略类型段；`name` 非法（见 `ParsePackSegment`）时返回空串。
         */
        static OSString MakePackURI(AssetType type,const AnsiString &pack_name,const OSString &target);

        /// `Parse(uri,default_type).ToString()`
        static OSString Normalize(const OSString &uri,AssetType default_type=AssetType::Unknown);
    };//struct AssetURI

    /// `AnsiString` → `OSString`（URI 段在内部是 `AnsiString`，定位段是 `OSString`）
    AnsiString AssetURISegmentToAnsi(const OSString &segment);
}//namespace hgl::asset
