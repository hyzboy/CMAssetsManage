/**------------------------------------------------------------------------\
|  资产包裹挂载表（asset_mount.toml）读写
|
|  这份文件登记「哪些目录算资源包、以什么名字挂进 pack(<name>)」。引擎侧只读它
|  （`graph::MountAssetSourcesFromToml`），本类是唯一写它的地方，因此 Qt GUI
|  与命令行共用同一份语义。
|
|  为什么不用 serialize::ToTomlText 直接回填：
|      现网的 asset_mount.toml 顶部有一整段讲字段语义的头注释，条目之间还夹着
|      「这条为什么关掉 load_manifest」这类说明。TOML 值树不携带注释，一次
|      往返就把这些活信息全洗掉 —— 对一份要长期人工维护的配置等于损坏文件。
|      所以这里的策略是**按原文块改写**：
|        · 未改动的条目原样输出（注释、空行、键顺序都不动）；
|        · 改动过的条目保留其中的注释行与未知键行，只重写已知的六个字段；
|        · 新增条目按最小字段集生成（默认值不写，避免噪音）；
|      一旦判定「改写会丢信息」（块数与解析出的条目数对不上、或某块里有无法
|      安全归位的跨行写法），就整体拒绝重写，让人工编辑兜底。
\*------------------------------------------------------------------------*/

#ifndef __HGL_ASSET_TOOLS_MOUNTTABLE_H__
#define __HGL_ASSET_TOOLS_MOUNTTABLE_H__

#include <hgl/type/String.h>
#include <hgl/type/ManagedArray.h>

namespace hgl
{
namespace asset
{
namespace tools
{

/// 一条 `[[mount]]` 的语义字段。与 ULRE 侧 `graph::AssetSourceMountConfig`
/// 一一对应，默认值也保持一致。
struct MountEntry
{
    AnsiString name;              ///<挂载名，对应 pack(<name>)
    OSString   root;              ///<目录根（相对当前工作目录或绝对路径）

    bool build_index   = true;    ///<扫描建索引
    bool load_manifest = true;    ///<挂载前读 <root>/.asset_manifest.toml
    bool save_manifest = false;   ///<对拍不一致时回写清单（只应离线做）
    bool only_read     = true;    ///<只读挂载
};

/// 一条记录 = 语义值 + 它在原文里的那一块
struct MountRecord
{
    MountEntry entry;

    AnsiString raw;           ///<原文块（含注释、空行与行尾换行）；空 = 本次新建
    bool modified = false;    ///<值改过，Save 时重新生成这一块
    bool locked   = false;    ///<块里有无法安全重排的写法：只读展示，禁止改写
};

/**
 * 挂载表文档。
 *
 * 生命周期：Load → 若干次 Add/Modify/Remove → Save。
 * 内含 ManagedArray，故不可拷贝；不负责线程安全 —— 它是离线工具的数据模型。
 */
class MountTable
{
    MountTable(const MountTable &)=delete;
    MountTable &operator=(const MountTable &)=delete;

    OSString   file_path;
    AnsiString prologue;              ///<首个 [[mount]] 之前的全部原文（头注释）
    AnsiString epilogue;              ///<其余无法归入任何条目的尾部原文
    AnsiString note;                  ///<非致命诊断，供界面提示
    bool       rewritable = false;    ///<false = 结构对不上，Save 会拒绝
    bool       dirty_ = false;        ///<有未落盘的用户改动（增删改过条目）

    ManagedArray<MountRecord> records;

    /// 用刚落盘的文本重新切一次块，让后续编辑继续保注释
    void RebaseToText(const AnsiString &text);

public:

    MountTable()=default;

    /// 读入并解析。文件读不到时清空表并把原因写进 out_error。
    bool Load(const OSString &path, AnsiString *out_error=nullptr);

    /// 从已有文本解析（测试、以及「从模板新建」用）。path 只用于后续 Save。
    bool LoadFromText(const OSString &path, const AnsiString &text, AnsiString *out_error=nullptr);

    /// 清成一张空表并带上标准头注释，供「配置文件缺失时新建」用。
    /// 传入 path 后，后续 Save() 就能在该位置落盘（否则空表无处可存）。
    void ResetNew(const OSString &path = OS_TEXT(""));

    /// 原子替换落盘（临时文件 + 改名）。
    bool Save(AnsiString *out_error=nullptr);

    /// 只生成整份文本，不落盘。不可安全重写时返回 false。
    bool BuildText(AnsiString &out_text) const;

public:

    const OSString   &GetPath() const { return file_path; }
    const AnsiString &GetPrologue() const { return prologue; }
    const AnsiString &GetEpilogue() const { return epilogue; }
    const AnsiString &GetNote() const { return note; }

    bool IsRewritable() const { return rewritable; }
    bool IsEmpty() const { return records.GetCount()<=0; }
    int  GetCount() const { return records.GetCount(); }

    /// 有没有还没落盘的改动。界面据此决定「保存」按钮亮不亮、关窗时问不问。
    /// 只反映条目增删改；注释与未知键的保真重写不算改动。
    bool IsDirty() const { return dirty_; }

    MountRecord       *Get(int index);
    const MountRecord *Get(int index) const;

    MountRecord       *Find(const AnsiString &name);
    const MountRecord *Find(const AnsiString &name) const;

    /// 追加一条新记录（同名已存在则失败）。
    bool Add(const MountEntry &entry, AnsiString *out_error=nullptr);

    /// 按挂载名改语义值（`name` 可改；locked 记录拒绝修改）。
    bool Modify(const AnsiString &name, const MountEntry &entry, AnsiString *out_error=nullptr);

    bool Remove(const AnsiString &name);

    /// 是否是引擎保留挂载名（apk / ext / data）—— 这些不该进挂载表。
    static bool IsReservedName(const AnsiString &name);

    /// 校验候选条目（名字合法、非保留、不与 self 里已有条目重复）。
    static bool Validate(const MountEntry &entry, const MountTable *self, AnsiString &out_error);

    /// 新建文件时的标准头注释。
    static const AnsiString &DefaultHeader();

};//class MountTable

}//namespace tools
}//namespace asset
}//namespace hgl

#endif//__HGL_ASSET_TOOLS_MOUNTTABLE_H__
