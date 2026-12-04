/**------------------------------------------------------------------------\
|  AssetPackManager —— 主窗口
|
|  「资源包」= 挂载表里的一个目录包（res、ShaderLibrary……），不是 APK 打包。
|
|  界面是资源管理器那一套（布局参考 p4view，功能仍是本工具自己的）：
|
|      ┌ 工具栏：打开工作区 / 刷新 / 检查 / 更新 / 打包 / 一键更新全部 / 扫描
|      ├ 选项条：哈希算法、忽略 only_read、注入 AssetID
|      ┌──────────────┬───────────────────────────────┐
|      │ 包 ComboBox  │ 路径 + 过滤框 + 递归 / 仅看差异 │
|      │ ＋ ✎ ✕ 保存  │                               │
|      │ 目录树       │        文件列表（着色）        │
|      └──────────────┴───────────────────────────────┘
|      └ LOG（工具输出 + 每一条差异）
|
|  颜色的参照物是 .asset_manifest.toml（不是 git）：绿=已收录、蓝=待更新、
|  橙=未收录、红=清单有盘上没、灰=不是资产。判定在内核 ListDirectory() 里做，
|  界面只负责上色，所以 CLI 与 GUI 永远给出同样的结论，单测也不需要装 Qt。
|
|  线程：Check/Apply/Scan 会哈希整包文件，必须在子线程跑，跑的时候用模态进度框
|  挡住界面 —— 模型本身不加锁（见 PackManagerModel.h），挡住就不会并发。
|  取消只停「下一个包」，当前包的写盘不能打断，否则会留下半张清单。
|  列目录（树展开 / 文件列表）是同步的：一层 stat + 一张缓存的清单，量级很小，
|  犯不着为它开线程；真出现超大目录再挪进 PackWorker。
\*------------------------------------------------------------------------*/

#ifndef __ASSET_PACK_MANAGER_MAINWINDOW_H__
#define __ASSET_PACK_MANAGER_MAINWINDOW_H__

#include <hgl/type/String.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/filesystem/FileSystem.h>

#include "MountTable.h"
#include "PackManagerModel.h"

#include <QString>
#include <QPoint>
#include <QMainWindow>
#include <QDialog>
#include <QThread>
#include <QObject>

QT_BEGIN_NAMESPACE
class QWidget;
class QLabel;
class QLineEdit;
class QCheckBox;
class QPushButton;
class QTreeWidget;
class QTreeWidgetItem;
class QPlainTextEdit;
class QAction;
class QComboBox;
class QProgressDialog;
class QSplitter;
class QCloseEvent;
QT_END_NAMESPACE

namespace hgl
{
namespace asset
{
namespace tools
{

/// 挂载条目编辑框：字段与 asset_mount.toml 一一对应，不多不少。
class MountEditDialog : public QDialog
{
    Q_OBJECT

public:

    /**
     * @param creating true=新建（名字可改）；false=编辑（名字是主键，锁死）。
     */
    MountEditDialog(QWidget *parent, const MountEntry &entry, bool creating);

    void Apply(MountEntry &out) const;

private:

    QLineEdit *name_;
    QLineEdit *root_;
    QCheckBox *build_index_;
    QCheckBox *load_manifest_;
    QCheckBox *save_manifest_;
    QCheckBox *only_read_;
};

/// 后台执行 Check / Apply / Scan 的线程。
class PackWorker : public QThread
{
    Q_OBJECT

public:

    enum Action
    {
        ActionCheck,       ///<只校验，绝不写盘
        ActionApply,       ///<更新一个包（写清单）
        ActionApplyAll,    ///<一键更新全部包
        ActionScan         ///<扫描未打包目录
    };

    PackWorker(PackManagerModel *model, Action action, int pack_index, bool with_id);

    /// 扫描结果直接写进调用方给的数组（模态进度框保证主线程这段时间不碰模型）。
    void SetUnmanagedOut(ManagedArray<UnmanagedDir> *out) { unmanaged_out_ = out; }

    /// 请求停止：只影响「下一个包」，当前包的写盘会跑完。
    void RequestStop() { stop_ = true; }

    bool StopRequested() const { return stop_; }

    /// 供工作线程里的观察者桥接调用（emit 得发生在 QThread 自己的对象上）。
    void EmitDiff(int pack_index, const QString &kind, const QString &path);
    void EmitProgress(const QString &text);

Q_SIGNALS:

    void DiffArrived(int pack_index, const QString &kind, const QString &path);
    void ProgressText(const QString &text);
    void FinishedOne(int pack_index, bool ok, const QString &message);

protected:

    void run() override;

private:

    PackManagerModel *model_;
    Action            action_;
    int               pack_index_;
    bool              with_id_;
    bool              stop_ = false;

    /// 扫描结果落地位置（MainWindow 持有，生命周期覆盖整个线程）。
    ManagedArray<UnmanagedDir> *unmanaged_out_ = nullptr;
};

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:

    MainWindow();
    ~MainWindow() override;

    /**
     * 建模型并首次刷新。挂载表路径由工作区推出（workspace/asset_mount.toml），
     * 不给单独参数：表名在引擎侧是固定约定，露出来只会多一个能填错的口子。
     */
    bool OpenWorkspace(const OSString &workspace, AnsiString *out_error);

private Q_SLOTS:

    void OnOpenWorkspace();
    void OnRefresh();
    void OnCheckSelected();
    void OnApplySelected();
    void OnPackSelected();          ///<更新 + 往源文件注入 AssetID
    void OnApplyAll();
    void OnScanUnmanaged();
    void OnAddPack();
    void OnEditMount();
    void OnRemoveMount();
    void OnSaveMounts();
    void OnAlgorithmChanged(const QString &text);

    void OnPackChanged(int index);       ///<ComboBox 换了资源包
    void OnTreeExpanded(QTreeWidgetItem *item);
    void OnTreeCurrentChanged();
    void OnTreeContextMenu(const QPoint &pos);
    void OnListContextMenu(const QPoint &pos);
    void OnListActivated(QTreeWidgetItem *item, int column);
    void OnFilterChanged();
    void OnClearLog();
    void OnRegisterDir();                ///<把树里选中的目录登记成资源包

    void OnDiffArrived(int pack_index, const QString &kind, const QString &path);
    void OnProgressText(const QString &text);
    void OnWorkerFinishedOne(int pack_index, bool ok, const QString &message);
    void OnWorkerDone();

protected:

    void closeEvent(QCloseEvent *event) override;

private:

    void BuildUi();
    void BuildToolBar();
    void BuildOptionsBar();
    void BuildTree();
    void BuildFileList();
    void BuildLogPanel();

    void RebuildAlgorithmCombo();
    void ReloadPackCombo();          ///<重建 ComboBox（保留当前选择）
    void ReloadView();               ///<树 + 列表整体重画
    void ReloadTree();               ///<重建树（根 + 第一层，深层靠展开）
    void FillTreeChildren(QTreeWidgetItem *node);
    void AppendDirNodes(QTreeWidgetItem *node, const AnsiString &parent_rel);
    void ReloadFileList();           ///<按当前节点重画文件列表
    void ApplyListFilter();          ///<只按过滤框/仅看差异隐藏已有行，不再碰磁盘
    void InsertFileRow(const PackFileItem &f);

    QString CurrentNodeRel() const;          ///<树里当前选中的目录（相对视图根）
    OSString ResolveViewDir(const QString &rel) const;
    int  CurrentPackIndex() const;           ///<ComboBox 选中的包；-1 = 未打包目录视图
    void SetControlsEnabled(bool enabled);
    void UpdatePackActionEnabled();          ///<包级按钮只在看某个包时可点
    void UpdateSaveButton();
    void UpdatePathLabel();
    void AppendLog(const QString &line);
    QProgressDialog *EnsureProgressDialog();   ///<首次用时才建，避免启动就多一个空窗口
    void StartWorker(PackWorker::Action action, int pack_index, bool with_id,
                     const QString &title);
    void WaitWorker();

    void OpenInExplorer(const QString &abs_path);
    void CopyToClipboard(const QString &text);

private:

    /// 值成员而不是指针：内核没有多态也不需要共享所有权，直接放对象可以避免
    /// new/delete 生命周期问题（本项目禁止手动内存管理）。
    PackManagerModel model_;

    QWidget         *central_ = nullptr;
    QWidget         *log_panel_ = nullptr;
    QSplitter       *split_ = nullptr;

    QComboBox       *pack_box_ = nullptr;
    QPushButton     *add_btn_ = nullptr;
    QPushButton     *edit_btn_ = nullptr;
    QPushButton     *remove_btn_ = nullptr;
    QPushButton     *save_button_ = nullptr;

    QTreeWidget     *tree_ = nullptr;
    QTreeWidget     *list_ = nullptr;

    QLabel          *path_label_ = nullptr;
    QLineEdit       *filter_ = nullptr;
    QCheckBox       *recurse_ = nullptr;
    QCheckBox       *diff_only_ = nullptr;

    QPlainTextEdit  *log_view_ = nullptr;
    QLabel          *status_line_ = nullptr;
    QComboBox       *algo_box_ = nullptr;
    QCheckBox       *force_box_ = nullptr;
    QCheckBox       *id_box_ = nullptr;
    QProgressDialog *progress_ = nullptr;

    /// 扫描出来的未打包目录。线程跑的时候界面被模态框挡住，主线程不会同时读它。
    ManagedArray<UnmanagedDir> unmanaged_;

    /// 一次列目录的结果。ReloadFileList 用完就清，只在填表期间有内容。
    ManagedArray<PackDirItem>  dirs_;
    ManagedArray<PackFileItem> files_;

    /// ComboBox 当前项对应的包下标；-1 = 「未打包目录」这个特殊视图，-2 = 还没有工作区。
    int  view_pack_ = -2;

    QAction *act_open_ = nullptr;
    QAction *act_refresh_ = nullptr;
    QAction *act_check_ = nullptr;
    QAction *act_apply_ = nullptr;
    QAction *act_pack_ = nullptr;
    QAction *act_all_ = nullptr;
    QAction *act_scan_ = nullptr;

    PackWorker *worker_ = nullptr;

    /// true = 这次跑的是目录扫描，结束后只刷未打包列表，不动挂载表。
    bool scanning_ = false;
};

}//namespace tools
}//namespace asset
}//namespace hgl

#endif//__ASSET_PACK_MANAGER_MAINWINDOW_H__
