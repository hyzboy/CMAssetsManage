/**------------------------------------------------------------------------\
|  AssetToolsCommon —— 资源包管理器的数据模型（Qt-free）
|
|  定位先说清楚：这里的「包」指**已挂载的目录资源包**（仓库根下的 `res`、
|  `ShaderLibrary` 这种，见 doc/Pack.md「资源包 ≠ APK」），不是 APK/IPA 打包。
|  本类负责的是：看清每个包里有什么、和清单差在哪、一键把差值写回清单。
|
|  为什么单独一层：
|      ManifestOps 给的是**过程**（扫描、比对、写盘），界面需要的是**状态**
|      （这个包现在什么情形、该给哪个按钮、按钮点了会怎样）。中间这层如果
|      省掉，判断逻辑就会散进槽函数里 —— 在 Qt 里既难测又容易和 CLI 说不一致。
|      所以规则都在这里，且全部不依赖 Qt，能被引擎单测直接覆盖。
|
|  依赖方向：只用 CMAssetsManage 自己的注册表（`GetSource` / `GetAssetsSourceNames`），
|  不引 ULRE 的 `graph::AssetSourceMount.h`。否则这个库就要求主仓库的头文件在
|  include 路径上，单独配置 CMAssetsManage 跑单测时会编不过。
|
|  线程：CheckPack / ApplyPack 会做真实 IO（可能要哈希整包文件），调用方应在
|  工作线程里跑；本类自身不加锁，一个实例同一时刻只允许一次操作。
\*------------------------------------------------------------------------*/

#ifndef __HGL_ASSET_TOOLS_PACKMANAGERMODEL_H__
#define __HGL_ASSET_TOOLS_PACKMANAGERMODEL_H__

#include "ManifestOps.h"
#include "MountTable.h"

#include <hgl/type/String.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/UnorderedMap.h>

namespace hgl
{
namespace asset
{
namespace tools
{

/// 一个资源包的状态。
struct PackInfo
{
    OSString   dir;             ///<包目录（挂载表里写的那条 root）
    AnsiString name;            ///<挂载名；空 = 尚未登记进挂载表

    bool dir_exists     = false;
    bool has_manifest   = false;
    bool only_read      = true;
    bool save_manifest  = false;
    bool locked         = false;    ///<挂载表里这块不能安全改写

    AnsiString manifest_algo;       ///<清单声明的算法；空 = 无清单
    AnsiString current_algo;        ///<工具当前生效算法
    bool       algo_stale   = false;///<清单用的是别的算法

    int64 file_count    = 0;        ///<目录里的文件数（只 stat，不算哈希）
    int64 total_size    = 0;
    int64 newest_mtime  = 0;        ///<最近一次文件改动时间
    int64 manifest_time = 0;        ///<清单 updated_at
    bool  newer_than_manifest = false;  ///<有文件比清单新 ⇒ 大概率该更新了

    bool indexed        = false;    ///<当前进程里已作为 pack(<name>) 登记
    int  index_count    = 0;        ///<已登记时的索引条目数

    PackDiffSummary diff;           ///<上次校验结果；全 0 表示与清单一致

    AnsiString note;                ///<给人看的一句话（错误/提示）

    bool IsManaged() const { return !name.IsEmpty(); }
    bool IsClean()   const { return diff.IsClean(); }

    /// 界面主状态文案：NeedsUpdate 的判断刻意保守 —— 宁可让人多点一次「检查」，
    /// 也不要一上来就声称「有差异」而让人怀疑工具。
    const char *StateText() const;
};

/// 工作区根下「还没被任何包收录」的目录（未打包目录）。
struct UnmanagedDir
{
    OSString   dir;                 ///<目录绝对路径
    AnsiString rel;                 ///<相对工作区根的显示路径（UTF-8，`/` 分隔）
    AnsiString suggested_name;      ///<建议挂载名（= 目录名，已避重、已避保留名）

    int64 file_count = 0;
    int64 total_size = 0;

    bool   has_manifest = false;    ///<其实已经是个包，只是没进挂载表
    bool   looks_asset  = false;    ///<内容像资产（认后缀，不猜）
    bool   inside_pack  = false;    ///<是某个已挂载包目录的子目录：不该单独成包
    bool   nested_mount = false;    ///<和别的挂载根重叠：需先解挂
    AnsiString note;
};

/**
 * 一个文件相对 `.asset_manifest.toml` 的状态。
 *
 * 参照物是**清单**，不是版本库 —— 清单里记了这个文件就是「已收录」。
 * 界面按它着色（绿=Listed、蓝=Changed、橙=Unlisted、红=Missing、灰=NotAsset），
 * 颜色归界面管，内核只给结论，这样命令行想复用时不必搬 Qt。
 */
enum PackFileMark
{
    PFM_NotAsset = 0,     ///<后缀不在资产表内，清单本来就不会收它
    PFM_Listed,           ///<清单已收录，盘上的大小与时间和清单一致
    PFM_Changed,          ///<清单已收录，但盘上大小或时间对不上（该更新了）
    PFM_Unlisted,         ///<是资产，清单里没有（该更新了）
    PFM_Missing,          ///<清单里有，盘上找不到（更新会把这条摘掉）
};

/// 目录节点的汇总计数（从该节点往下数若干层）。
/// 目录树靠它在一眼看出「哪一支还没提交」，不用逐个点开。
struct PackDirStat
{
    int64 dirs     = 0;     ///<后代目录数
    int64 files    = 0;     ///<后代文件数（含非资产）
    int64 assets   = 0;     ///<其中像资产的条数
    int64 listed   = 0;
    int64 changed  = 0;
    int64 unlisted = 0;
    int64 missing  = 0;     ///<清单记了、盘上没有。列表会用，徽章不填（见 ListDirectory）
};

/// 目录树的一个子节点。
struct PackDirItem
{
    AnsiString  name;       ///<目录名
    AnsiString  rel;        ///<相对包根（`/` 分隔）
    PackDirStat stat;
};

/// 文件列表的一行。
struct PackFileItem
{
    AnsiString name;        ///<文件名
    AnsiString rel;         ///<相对包根（`/` 分隔）
    AnsiString logical;     ///<派生的逻辑路径；非资产时为空
    AnsiString type;        ///<资产类型名（Geo/Texture/…）；非资产时为空
    AnsiString id;          ///<清单里的 AssetID；未收录时为空
    AnsiString hash;        ///<清单里的内容哈希；未收录时为空
    int64      size  = 0;
    int64      mtime = 0;   ///<平台原生时间刻度（与清单 entry.mtime 同源）
    int        mark  = PFM_NotAsset;
};

/// 检查 / 更新过程中的进度回报。
struct PackProgress
{
    AnsiString stage;           ///<当前阶段文本
    int        percent = -1;    ///<0..100，-1 = 不确定
    int        done    = 0;     ///<已完成条目
    int        total   = 0;     ///<条目总数
    bool       busy    = false;
};

/// 检查（或更新）一个包的回报接口。
///
/// 用接口而不是回调对象，是为了让 CLI 与 Qt 各自用最顺手的方式接收：
/// Qt 侧在 emitting 信号时要保持 UI 可响应，回调里不能做阻塞 IO。
class IPackObserver
{
public:

    virtual ~IPackObserver()=default;

    /// 阶段/进度变化。同一阶段可能被反复上报，实现方按幂等处理。
    virtual void OnPackProgress(const PackProgress &progress) = 0;

    /// 一条具体差异。`kind` 取自 ManifestOps（「新增」「已删」「内容变」「改名」…）。
    virtual void OnPackDiff(const char *kind, const AssetIndexEntry &entry) = 0;
};

/**
 * 资源包管理器模型。
 *
 * 用法：Init → Refresh → 逐包 CheckPack()/ApplyPack() → 需要改挂载关系时用
 * AddPack()/UpdateMount()/RemoveMount()（后三者只改内存，SaveMounts() 才落盘）。
 */
class PackManagerModel
{
    PackManagerModel(const PackManagerModel &)=delete;
    PackManagerModel &operator=(const PackManagerModel &)=delete;

    OSString workspace;                 ///<工作区根（通常是仓库根）
    OSString mount_path;                ///<asset_mount.toml 的路径
    MountTable mounts;
    AnsiString algo;                    ///<工具当前算法；空 = 用清单声明的/默认
    bool     inject_id = false;         ///<「打包」时顺手把 AssetID 写进源文件
    bool     force_writable_ = false;   ///<忽略挂载项的 only_read（「一键更新」勾选强制时用）

    ManagedArray<PackInfo> packs;

    /// 归一化目录 → packs 下标。用哈希表是因为「这个目录属于哪个包」在扫描
    /// 未打包目录时要问上千次，线性查找会让扫描变成 O(n²)。
    UnorderedMap<AnsiString, int> dir_index;

    static AnsiString DirKey(const OSString &dir);

    int FindPackByDir(const OSString &dir) const;
    int FindPackByName(const AnsiString &name) const;

    /// 只 stat 一遍目录，把文件数/总大小/最近改动填进 info（不算哈希、不读内容）
    /// 目录统计。`algo` 是当前生效的哈希算法选择，用于回填 current_algo/algo_stale；
    /// 本函数是静态的，拿不到成员，必须由调用方显式传入。
    static void StatPackDirectory(PackInfo &info, const AnsiString &algo);

    /// 由挂载表重建 packs 列表与 dir 索引
    void RebuildFromMounts();

    /// 未打包目录扫描的单层递归（工作区根下 depth 层，最多 limit 层）。
    /// taken 是 `,name,` 形式的已占用名集合，同层兄弟目录之间也要避重。
    void ScanLevel(const OSString &dir, int depth, int limit, bool skip_hidden,
                   ManagedArray<UnmanagedDir> &out, AnsiString &taken) const;

    /**
     * 清单缓存：切目录时不该反复读整张 `.asset_manifest.toml`（大包上千条）。
     * 包根或清单文件自身的 mtime 变了才重载。
     *
     * 本类不加锁（见文件头约定），界面侧把浏览固定在一条工作线程上调用即可。
     */
    struct ManifestCache
    {
        OSString   root;
        AnsiString root_text;             ///<归一化包根前缀（`/` 分隔、保留大小写）
        int64      manifest_mtime = 0;    ///<清单文件自己的 mtime（平台刻度）
        bool       has_manifest = false;

        AssetIndexTable table;                        ///<不可拷贝，只能就地持有
        ManagedArray<AssetIndexEntry> all;            ///<table 的快照，反查「清单有盘上无」用
    };

    mutable ManifestCache mcache_;
    mutable bool          mcache_valid = false;

    /// 取（必要时重载）pack_root 的清单到 mcache_。读不下来返回 false 并填 out_error。
    bool FetchManifest(const OSString &pack_root, AnsiString *out_error) const;

    /// 盘上的一个文件 → 清单结论（Missing 不由本函数产生）。
    void ClassifyFile(const ManifestCache &mc, const AnsiString &rel,
                      int64 size, int64 mtime, PackFileItem &out) const;

    /// 从 dir 往下数最多 depth 层做汇总计数（0 = 只算 dir 自身一层的文件）。
    void FillDirStat(const ManifestCache &mc, const OSString &dir, AnsiString &rel,
                     int depth, PackDirStat &out, const bool *stop) const;

public:

    PackManagerModel()=default;

    /// 设置工作区根与挂载表路径，并读入挂载表。
    /// 文件读不到不算失败：表留空，用户仍可「从目录新建包」。
    bool Init(const OSString &workspace_root, const OSString &mount_toml,
              AnsiString *out_error=nullptr);

    const OSString   &GetWorkspace() const { return workspace; }
    const OSString   &GetMountPath() const { return mount_path; }
    const AnsiString &GetAlgorithm() const { return algo; }
    void SetAlgorithm(const AnsiString &name) { algo = name; }

    bool GetInjectID() const { return inject_id; }
    void SetInjectID(bool on) { inject_id = on; }

    /**
     * 是否无视挂载项的 `only_read` 去更新清单。
     *
     * 默认关：只读是用户写进表里的明确意图（通常是「这批资源由别的流程维护」），
     * 工具不该替他改。界面把它做成一个要主动勾的选项，勾了才允许批量写入只读包。
     */
    bool GetForceWritable() const { return force_writable_; }
    void SetForceWritable(bool on) { force_writable_ = on; }

    MountTable       &GetMounts() { return mounts; }
    const MountTable &GetMounts() const { return mounts; }

    int  GetPackCount() const { return packs.GetCount(); }

    /// 指向内部记录，下次 Refresh/增删挂载后失效。
    const PackInfo *GetPack(int index) const;

    const PackInfo *FindPack(const AnsiString &name) const;

    /// 重读挂载表 + 已登记来源，刷新每包状态（只 stat，不算哈希，快）。
    void Refresh(IPackObserver *observer=nullptr);

    /// 校验一个包：扫描 + 双向对拍，**不写盘**。
    bool CheckPack(int index, IPackObserver *observer=nullptr, AnsiString *out_error=nullptr);

    /// 更新一个包：校验 + 写清单（+ 可选注入 AssetID）。
    bool ApplyPack(int index, bool with_id, IPackObserver *observer=nullptr,
                   AnsiString *out_error=nullptr);

    /// 一键更新/打包所有包。返回成功处理的包数，*out_failed 累加失败包数。
    int  ApplyAll(bool with_id, IPackObserver *observer=nullptr, int *out_failed=nullptr);

    /// 扫描工作区根下没被任何包收录的目录。
    /// skip_hidden = 忽略 `.` 开头的目录；deep = 递归到任意层（默认只列一层）。
    void ScanUnmanagedDirs(ManagedArray<UnmanagedDir> &out_dirs, bool skip_hidden=true,
                           bool deep=false) const;

    /**
     * 列出一个目录的内容，并按包清单给每个文件定状态（资源管理器视图用）。
     *
     * `pack_root` 决定清单文件的位置和相对路径基准，`dir` 必须在它之下
     * （目录树本来就只从包根往下长）；不在之下直接报错返回 false，
     * 因为此时「相对包根的物理路径」无从算起，清单比对没有意义。
     *
     * 只 stat + 查清单，**不算内容哈希、不写任何东西**，所以切目录很快；
     * 权威差异请用 CheckPack（它算哈希，结论进 PackInfo::diff 与日志）。
     *
     * `sub_depth` 是每个子目录徽章的汇总深度：0 = 不统计（stat 全 0），
     * 1 = 只数该目录自己一层的文件，n = 再往下数 n-1 层，-1 = 不限。
     * 每多一层就多一轮目录 IO，默认 2 是「能看出哪支没提交」和
     * 「点开不卡」之间的折中。徽章不含 `PFM_Missing`（见 PackDirStat 注释）。
     *
     * `recursive` = true 时 out_files 连同后代目录里的文件一起给
     * （目录树仍只列一层，靠 itemExpanded 继续展开）。
     *
     * `stop` 非空且为 true 时提前收尾：已收集的部分照常返回，仍算成功。
     * 工作线程被取消时用它少做无用功。
     */
    bool ListDirectory(const OSString &pack_root, const OSString &dir,
                       ManagedArray<PackDirItem> &out_dirs,
                       ManagedArray<PackFileItem> &out_files,
                       int sub_depth=2, bool recursive=false,
                       AnsiString *out_error=nullptr, const bool *stop=nullptr) const;

    /// 丢弃清单缓存。清单写盘后（ApplyPack/AddPack/挂载改动）与 Refresh 自动调用。
    void InvalidateManifestCache() const;

    /// 把一个已存在的目录登记为新包：加挂载条目 + 生成清单。
    /// 只改内存，落盘仍需 SaveMounts()。
    bool AddPack(const OSString &dir, const AnsiString &name, IPackObserver *observer=nullptr,
                 AnsiString *out_error=nullptr);

    /// 改一条挂载记录（index 为 packs 下标）。
    bool UpdateMount(int index, const MountEntry &entry, AnsiString *out_error=nullptr);

    bool RemoveMount(int index, AnsiString *out_error=nullptr);

    /// 挂载表落盘。
    bool SaveMounts(AnsiString *out_error);

    /// 挂载表是否被改过还没落盘。
    bool IsMountDirty() const;

    /// 汇总一句话状态，供标题栏/状态栏用。
    void BuildStatusLine(AnsiString &out_line) const;

    /// 把目录解析成工作区下的绝对路径（相对路径以 workspace 为基准）。
    /// 注意：挂载表里的 root 可能就是相对路径（`res`），本函数返回它展开后的绝对形式。
    OSString ResolveDir(const AnsiString &path) const;

    /// OSString 版：挂载条目里的 root 本来就是 OSString，不必绕一圈 UTF-8。
    OSString ResolveDir(const OSString &path) const;

};//class PackManagerModel

}//namespace tools
}//namespace asset
}//namespace hgl

#endif//__HGL_ASSET_TOOLS_PACKMANAGERMODEL_H__
