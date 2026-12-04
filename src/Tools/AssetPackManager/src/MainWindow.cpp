/**------------------------------------------------------------------------\
|  AssetPackManager —— 主窗口实现
|
|  这里只做四件事：摆控件、把内核目录状态画进树和表、把用户动作转成内核调用、
|  把每一条差异写进 LOG。
|  「这个文件算不算已收录」「该不该写盘」这类判断全在 AssetToolsCommon 的
|  ListDirectory()/ClassifyFile() 里，界面只按 PackFileItem.mark 上色 —— 否则
|  CLI 与 GUI 迟早对同一个包给出不同结论。
|
|  目录树与文件列表是同步刷新的（一层 stat + 一张缓存清单，量级很小）；
|  Check/Apply/Scan 要哈希整包文件，仍在 PackWorker 里跑，外面套模态进度框挡住界面。
\*------------------------------------------------------------------------*/

#include "MainWindow.h"

#include <hgl/log/Log.h>
#include <hgl/utf.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Filename.h>

#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QBrush>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QCursor>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QList>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressDialog>
#include <QPushButton>
#include <QSplitter>
#include <QStatusBar>
#include <QStyle>
#include <QToolBar>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QUrl>
#include <QVBoxLayout>
#include <QVariant>

namespace hgl
{
namespace asset
{
namespace tools
{

//── 字符串桥 ─────────────────────────────────────────────────────────────

/**
 * OSString → AnsiString（UTF-8）。
 *
 * 内核统一用 UTF-8 的 AnsiString 存名字与错误文案，界面拿到 OSString 时过这一道。
 * reinterpret_cast 是安全的：char8 与 char 布局一致，引擎里到处是同样写法。
 */
static AnsiString Narrow(const OSString &os)
{
    const U8String u8 = ToU8String(os);

    return AnsiString(reinterpret_cast<const char *>(u8.c_str()), u8.Length());
}

static QString QFromAnsi(const AnsiString &text)
{
    return QString::fromUtf8(text.c_str());
}

/// 索引条目里的路径是 U8String（String<u8char>），与 AnsiString 不同型，单独过一道。
static QString QFromU8(const U8String &text)
{
    return QString::fromUtf8(reinterpret_cast<const char *>(text.c_str()), text.Length());
}

static AnsiString AnsiFromQ(const QString &text)
{
    const QByteArray u8 = text.toUtf8();

    return AnsiString(reinterpret_cast<const char *>(u8.constData()), u8.size());
}

static OSString OsFromQ(const QString &text)
{
    return ToOSString(text.toUtf8().constData());
}

static QString QFromOs(const OSString &os)
{
    return QFromAnsi(Narrow(os));
}

//── 数值/时间格式化 ───────────────────────────────────────────────────────

/// 字节数转人话：表格里放裸数字没法读。
static QString HumanSize(int64 bytes)
{
    if (bytes < 0)
        return QStringLiteral("-");

    static const char *units[] = { "B", "KB", "MB", "GB", "TB" };

    double v = (double)bytes;
    int    u = 0;

    while ((v >= 1024.0) && (u < 4))
    {
        v /= 1024.0;
        ++u;
    }

    return QString::number(v, 'f', (u == 0) ? 0 : 1) + QLatin1String(units[u]);
}

/// unix 秒 → 文本。清单里的 updated_at 是这个刻度。
static QString HumanTime(int64 seconds)
{
    if (seconds <= 0)
        return QStringLiteral("-");

    return QDateTime::fromSecsSinceEpoch((qint64)seconds)
                        .toString(QStringLiteral("yyyy-MM-dd HH:mm"));
}

/**
 * 文件 mtime → 文本。
 *
 * PackFileItem.mtime 与清单 entry.mtime 同源，都是 EnumFile 给的平台原生刻度
 * （Windows 是 FILETIME，100ns 自 1601-01-01）。别和清单的 updated_at（unix 秒）混用。
 * 非 Windows 上这个换算不成立，量级判断会落到 "-"，宁可显示不知道也不显示错的。
 */
static QString HumanMtime(int64 ticks)
{
    static const int64 kYear2000FileTime = 126227772000000000LL;
    static const int64 kFileTimeToUnix   = 116444736000000000LL;

    if (ticks < kYear2000FileTime)
        return QStringLiteral("-");

    const qint64 sec = (qint64)((ticks - kFileTimeToUnix) / 10000000LL);

    return QDateTime::fromSecsSinceEpoch(sec).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
}

//── 列 / 角色定义 ─────────────────────────────────────────────────────────

enum TreeColumn
{
    tcName = 0,
    tcFiles,
    tcAssets,
    tcDiff,
    tcTreeColumns
};

enum FileColumn
{
    fcName = 0,
    fcLogical,
    fcType,
    fcID,
    fcSize,
    fcTime,
    fcMark,
    fcHash,
    fcFileColumns
};

enum ItemRole
{
    roleRel       = Qt::UserRole + 1,   ///<QString：相对视图根，`/` 分隔，空 = 根
    roleAbs       = Qt::UserRole + 2,   ///<QString：绝对路径（平台分隔符）
    roleMark      = Qt::UserRole + 3,   ///<int：PackFileMark
    roleUnmanaged = Qt::UserRole + 4,   ///<int：1 = 这一行来自扫描出的未打包目录
    roleLoaded    = Qt::UserRole + 5    ///<int：1 = 这一层已经填过子节点
};

/// 徽章一次展开往下算几层。2 = 子目录自己 + 它的直接子目录，够标色又不至于整包遍历。
static const int kBadgeDepth = 2;

/// 颜色只在这里定义一次，和 PackManagerModel.h 里 PFM_* 的注释保持一致。
static QColor MarkColor(int mark)
{
    switch (mark)
    {
    case PFM_Listed:   return QColor(0, 128, 0);      // 绿：清单里有、内容没变
    case PFM_Changed:  return QColor(0, 96, 200);     // 蓝：清单里有、大小或时间变了
    case PFM_Unlisted: return QColor(204, 122, 0);    // 橙：像资产但清单里没有
    case PFM_Missing:  return QColor(204, 40, 40);    // 红：清单记了、盘上没了
    default:           return QColor(130, 130, 130);  // 灰：不是资产（txt/hlsl/清单本身…）
    }
}

static QString MarkText(int mark)
{
    switch (mark)
    {
    case PFM_Listed:   return QStringLiteral("已收录");
    case PFM_Changed:  return QStringLiteral("待更新");
    case PFM_Unlisted: return QStringLiteral("未收录");
    case PFM_Missing:  return QStringLiteral("缺失");
    default:           return QStringLiteral("非资产");
    }
}

/// 目录徽章：有差异就报数，干净打个 OK，整层没有资产就留空。
static QString DirBadgeText(const PackDirStat &st)
{
    const int diff = (int)(st.changed + st.unlisted);

    if (st.assets <= 0)
        return QString();

    if (diff > 0)
        return QStringLiteral("! %1").arg(diff);

    return QStringLiteral("OK");
}

static QStringList MakeHeaders(const char **titles, int count)
{
    QStringList headers;

    for (int i = 0; i < count; ++i)
        headers << QString::fromUtf8(titles[i]);

    return headers;
}

static void TuneTree(QTreeWidget *view, const char **titles, int columns)
{
    view->setHeaderLabels(MakeHeaders(titles, columns));
    view->setRootIsDecorated(true);
    view->setUniformRowHeights(true);
    view->setAllColumnsShowFocus(true);
    view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    view->setSelectionBehavior(QAbstractItemView::SelectRows);
    view->setSelectionMode(QAbstractItemView::ExtendedSelection);
    view->setAlternatingRowColors(true);
    view->setContextMenuPolicy(Qt::CustomContextMenu);
    view->header()->setStretchLastSection(true);
}

// 包名 → 挂载表下标。PackManagerModel::FindPackByName 是私有的，这里用公开接口等价实现。
static int IndexOfPackByName(PackManagerModel &model, const AnsiString &name)
{
    if (name.IsEmpty())
        return -1;

    for (int i = 0; i < model.GetPackCount(); ++i)
    {
        const PackInfo *info = model.GetPack(i);

        if (info && (info->name == name))
            return i;
    }

    return -1;
}


//────────────────────────────────────────────────────────────────────────
// MountEditDialog
//────────────────────────────────────────────────────────────────────────

MountEditDialog::MountEditDialog(QWidget *parent, const MountEntry &entry, bool creating)
    :QDialog(parent)
{
    setWindowTitle(creating ? QStringLiteral("新建挂载项")
                            : QStringLiteral("编辑挂载项 - ") + QFromAnsi(entry.name));

    QFormLayout *form = new QFormLayout(this);

    name_ = new QLineEdit(QFromAnsi(entry.name), this);
    root_ = new QLineEdit(QFromOs(entry.root), this);

    // 名字是 asset_mount.toml 里条目的主键：改名等于「删一条 + 加一条」，
    // 原条目的注释会整块丢掉，所以编辑态锁死，要改名请删除后重建。
    name_->setReadOnly(!creating);

    if (!creating)
        name_->setToolTip(QStringLiteral("挂载名是条目主键，不可修改；要改名请删除后新建。"));

    build_index_   = new QCheckBox(QStringLiteral("挂载时建索引 (build_index)"), this);
    load_manifest_ = new QCheckBox(QStringLiteral("读 .asset_manifest.toml (load_manifest)"), this);
    save_manifest_ = new QCheckBox(QStringLiteral("允许回写清单 (save_manifest，仅离线维护用)"), this);
    only_read_     = new QCheckBox(QStringLiteral("只读挂载 (only_read)"), this);

    build_index_->setChecked(entry.build_index);
    load_manifest_->setChecked(entry.load_manifest);
    save_manifest_->setChecked(entry.save_manifest);
    only_read_->setChecked(entry.only_read);

    QPushButton *browse = new QPushButton(QStringLiteral("浏览…"), this);

    QObject::connect(browse, &QPushButton::clicked, this,
        [this](bool)
        {
            const QString dir = QFileDialog::getExistingDirectory(this,
                QStringLiteral("选择资源包目录"), root_->text());

            if (!dir.isEmpty())
                root_->setText(QDir::toNativeSeparators(dir));
        });

    QHBoxLayout *root_row = new QHBoxLayout();

    root_row->addWidget(root_);
    root_row->addWidget(browse);

    form->addRow(QStringLiteral("挂载名"), name_);
    form->addRow(QStringLiteral("目录"), root_row);
    form->addRow(QString(), build_index_);
    form->addRow(QString(), load_manifest_);
    form->addRow(QString(), save_manifest_);
    form->addRow(QString(), only_read_);

    QDialogButtonBox *box =
        new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);

    QObject::connect(box, &QDialogButtonBox::accepted, this, &QDialog::accept);
    QObject::connect(box, &QDialogButtonBox::rejected, this, &QDialog::reject);

    form->addRow(box);

    resize(540, 300);
}

void MountEditDialog::Apply(MountEntry &out) const
{
    out.name          = AnsiFromQ(name_->text().trimmed());
    out.root          = OsFromQ(root_->text().trimmed());
    out.build_index   = build_index_->isChecked();
    out.load_manifest = load_manifest_->isChecked();
    out.save_manifest = save_manifest_->isChecked();
    out.only_read     = only_read_->isChecked();
}

//────────────────────────────────────────────────────────────────────────
// PackWorker
//────────────────────────────────────────────────────────────────────────

namespace
{

/**
 * 内核回调 → Qt 信号。
 *
 * 信号必须经由 PackWorker 这个 QThread 对象发出：跨线程投递按 sender 所在线程决定，
 * 从一个局部对象发信号会把界面代码拽进工作线程跑。
 */
class WorkerObserver : public IPackObserver
{
    PackWorker *worker_;
    int         index_;

public:

    WorkerObserver(PackWorker *worker, int index) :worker_(worker),index_(index) {}

    void OnPackProgress(const PackProgress &progress) override
    {
        if (!worker_)
            return;

        QString text = QFromAnsi(progress.stage);

        if (progress.total > 0)
            text += QStringLiteral("  (%1/%2)").arg(progress.done).arg(progress.total);

        worker_->EmitProgress(text);
    }

    void OnPackDiff(const char *kind, const AssetIndexEntry &entry) override
    {
        if (!worker_)
            return;

        worker_->EmitDiff(index_, QString::fromUtf8(kind ? kind : "?"),
                          QFromU8(entry.logical_path));
    }
};

}//namespace

PackWorker::PackWorker(PackManagerModel *model, Action action, int pack_index, bool with_id)
    :model_(model),action_(action),pack_index_(pack_index),with_id_(with_id)
{
}

void PackWorker::EmitDiff(int pack_index, const QString &kind, const QString &path)
{
    Q_EMIT DiffArrived(pack_index, kind, path);
}

void PackWorker::EmitProgress(const QString &text)
{
    Q_EMIT ProgressText(text);
}

void PackWorker::run()
{
    if (!model_)
        return;

    AnsiString error;

    switch (action_)
    {
    case ActionCheck:
        {
            WorkerObserver obs(this, pack_index_);

            const bool ok = model_->CheckPack(pack_index_, &obs, &error);
            const PackInfo *info = model_->GetPack(pack_index_);

            // 成功时直接把差异摘要当消息，界面不用再回读模型
            const QString msg = ok ? QFromAnsi(info ? info->diff.FormatOneLine() : AnsiString())
                                   : QFromAnsi(error);

            Q_EMIT FinishedOne(pack_index_, ok, msg);
        }
        break;

    case ActionApply:
        {
            WorkerObserver obs(this, pack_index_);

            const bool ok = model_->ApplyPack(pack_index_, with_id_, &obs, &error);
            const PackInfo *info = model_->GetPack(pack_index_);
            const QString who = info ? QFromAnsi(info->name)
                                     : QStringLiteral("#%1").arg(pack_index_);

            Q_EMIT FinishedOne(pack_index_, ok,
                               ok ? (QStringLiteral("已更新 ") + who)
                                  : (who + QStringLiteral(": ") + QFromAnsi(error)));
        }
        break;

    case ActionApplyAll:
        {
            // 逐包调用，而不是走 model_->ApplyAll()：中途要能响应「中止」。
            // 中止只停在包与包之间 —— 正在写的那张清单必须写完，否则留下半张表。
            const int count = model_->GetPackCount();

            for (int i = 0; i < count; ++i)
            {
                if (stop_)
                {
                    Q_EMIT FinishedOne(-1, false, QStringLiteral("已中止，剩余包未处理"));
                    break;
                }

                const PackInfo *info = model_->GetPack(i);

                if (!info)
                    continue;

                if (!info->dir_exists)
                {
                    Q_EMIT FinishedOne(i, false,
                        QFromAnsi(info->name) + QStringLiteral(": 目录不存在，跳过"));
                    continue;
                }

                if (info->locked && !model_->GetForceWritable())
                {
                    Q_EMIT FinishedOne(i, false,
                        QFromAnsi(info->name) + QStringLiteral(": 条目不可安全改写，跳过"));
                    continue;
                }

                WorkerObserver obs(this, i);

                error.Clear();

                const bool ok = model_->ApplyPack(i, with_id_, &obs, &error);

                Q_EMIT FinishedOne(i, ok,
                    ok ? (QStringLiteral("已更新 ") + QFromAnsi(info->name))
                       : (QFromAnsi(info->name) + QStringLiteral(": ") + QFromAnsi(error)));
            }
        }
        break;

    case ActionScan:
        {
            if (unmanaged_out_)
                model_->ScanUnmanagedDirs(*unmanaged_out_, true, false);
        }
        break;
    }
}

//────────────────────────────────────────────────────────────────────────
// MainWindow
//────────────────────────────────────────────────────────────────────────

MainWindow::MainWindow()
    :QMainWindow(nullptr)
{
    BuildUi();
    BuildToolBar();
    BuildOptionsBar();

    setWindowTitle(QStringLiteral("资源包管理器"));
    resize(1280, 780);

    SetControlsEnabled(false);
    UpdatePathLabel();
}

MainWindow::~MainWindow()
{
    WaitWorker();
}

bool MainWindow::OpenWorkspace(const OSString &workspace, AnsiString *out_error)
{
    // 表名固定：引擎侧 MountAssetSourcesFromToml 用的就是这个约定，
    // 露出来只会多一个能填错的口子。
    const OSString mount = filesystem::JoinPathWithFilename(workspace, OS_TEXT("asset_mount.toml"));

    if (!model_.Init(workspace, mount, out_error))
        return false;

    model_.Refresh(nullptr);

    RebuildAlgorithmCombo();
    ReloadPackCombo();
    ReloadView();
    UpdateSaveButton();

    // 主窗口建好时还没工作区，控件是禁用的；打开成功才放开（main.cpp 也走这条路）
    SetControlsEnabled(true);

    AnsiString line;

    model_.BuildStatusLine(line);

    status_line_->setText(QFromAnsi(line));

    AppendLog(QStringLiteral("工作区 ") + QFromOs(model_.GetWorkspace()));
    AppendLog(QStringLiteral("挂载表 ") + QFromOs(model_.GetMountPath()));

    // 风格打在日志里：颜色是行前景色画的，出问题时先确认实际生效的是哪套 QStyle。
    // Qt 给 objectName 用的是小写（"fusion"），显示时首字母大写免得看着像笔误。
    if (const QStyle *st = QApplication::style())
    {
        QString name = st->objectName().isEmpty()
                           ? QString::fromLatin1(st->metaObject()->className())
                           : st->objectName();

        if (!name.isEmpty())
            name[0] = name.at(0).toUpper();

        AppendLog(QStringLiteral("界面风格 ") + name);
    }

    if (!model_.GetMounts().GetNote().IsEmpty())
        AppendLog(QStringLiteral("提示 ") + QFromAnsi(model_.GetMounts().GetNote()));

    return true;
}

void MainWindow::BuildUi()
{
    central_ = new QWidget(this);

    setCentralWidget(central_);

    BuildTree();
    BuildFileList();
    BuildLogPanel();

    //── 左：包 ComboBox + 包操作按钮 + 目录树 ──
    QWidget     *left  = new QWidget(central_);
    QVBoxLayout *llay  = new QVBoxLayout(left);

    llay->setContentsMargins(0, 0, 0, 0);
    llay->setSpacing(4);

    add_btn_    = new QPushButton(QStringLiteral("新增"), left);
    edit_btn_   = new QPushButton(QStringLiteral("编辑"), left);
    remove_btn_ = new QPushButton(QStringLiteral("移除"), left);
    save_button_ = new QPushButton(QStringLiteral("保存挂载表"), left);

    pack_box_   = new QComboBox(left);

    pack_box_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    pack_box_->setToolTip(QStringLiteral("当前工程挂载的资源目录；最后一项「未打包目录」看没进挂载表的目录。"));

    for (QPushButton *b : { add_btn_, edit_btn_, remove_btn_, save_button_ })
        b->setAutoDefault(false);

    add_btn_->setToolTip(QStringLiteral("从任意已存在目录新建包（只改内存，落盘要点保存）"));
    edit_btn_->setToolTip(QStringLiteral("编辑当前包的挂载项"));
    remove_btn_->setToolTip(QStringLiteral("把当前包从 asset_mount.toml 移除（不删磁盘文件）"));

    QHBoxLayout *sel = new QHBoxLayout();

    sel->setSpacing(4);
    sel->addWidget(new QLabel(QStringLiteral("资源包"), left));
    sel->addWidget(pack_box_, 1);
    sel->addWidget(add_btn_);
    sel->addWidget(edit_btn_);
    sel->addWidget(remove_btn_);
    sel->addWidget(save_button_);

    llay->addLayout(sel);
    llay->addWidget(tree_, 1);

    //── 右：路径行 + 递归/差异开关 + 文件列表 ──
    QWidget     *right = new QWidget(central_);
    QVBoxLayout *rlay  = new QVBoxLayout(right);

    rlay->setContentsMargins(0, 0, 0, 0);
    rlay->setSpacing(4);

    QHBoxLayout *tools = new QHBoxLayout();

    tools->setSpacing(6);
    tools->addWidget(path_label_, 1);
    tools->addWidget(recurse_);
    tools->addWidget(diff_only_);
    tools->addWidget(new QLabel(QStringLiteral("过滤"), right));
    tools->addWidget(filter_, 0);

    rlay->addLayout(tools);
    rlay->addWidget(list_, 1);

    QSplitter *sp = new QSplitter(Qt::Horizontal, central_);

    sp->addWidget(left);
    sp->addWidget(right);
    sp->setStretchFactor(0, 2);
    sp->setStretchFactor(1, 5);
    sp->setSizes(QList<int>() << 320 << 940);
    sp->setCollapsible(0, false);

    split_ = sp;

    QVBoxLayout *root = new QVBoxLayout(central_);

    root->setContentsMargins(6, 6, 6, 6);
    root->setSpacing(6);
    root->addWidget(sp, 3);
    root->addWidget(log_panel_, 1);

    status_line_ = new QLabel(this);

    // 进度对话框延后到第一次跑后台任务时才建（见 EnsureProgressDialog），
    // 否则一个从没用过的空对话框会先占住一个顶层窗口。

    QObject::connect(pack_box_, SIGNAL(currentIndexChanged(int)), this, SLOT(OnPackChanged(int)));
    QObject::connect(add_btn_, &QPushButton::clicked, this, &MainWindow::OnAddPack);
    QObject::connect(edit_btn_, &QPushButton::clicked, this, &MainWindow::OnEditMount);
    QObject::connect(remove_btn_, &QPushButton::clicked, this, &MainWindow::OnRemoveMount);
    QObject::connect(save_button_, &QPushButton::clicked, this, &MainWindow::OnSaveMounts);

    statusBar()->addWidget(status_line_, 1);

    setMinimumSize(1020, 640);
}

void MainWindow::BuildTree()
{
    static const char *ttitles[tcTreeColumns] =
    {
        "目录", "文件", "资产", "状态"
    };

    tree_ = new QTreeWidget(central_);

    TuneTree(tree_, ttitles, tcTreeColumns);

    tree_->setColumnWidth(tcName, 260);
    tree_->header()->setSectionResizeMode(tcName, QHeaderView::Interactive);
    tree_->header()->setSectionResizeMode(tcFiles, QHeaderView::ResizeToContents);
    tree_->header()->setSectionResizeMode(tcAssets, QHeaderView::ResizeToContents);

    QObject::connect(tree_, &QTreeWidget::itemExpanded, this, &MainWindow::OnTreeExpanded);
    QObject::connect(tree_, &QTreeWidget::itemSelectionChanged, this, &MainWindow::OnTreeCurrentChanged);
    QObject::connect(tree_, &QTreeWidget::customContextMenuRequested,
                     this, &MainWindow::OnTreeContextMenu);
}

void MainWindow::BuildFileList()
{
    static const char *ftitles[fcFileColumns] =
    {
        "名称", "逻辑路径", "类型", "AssetID", "大小", "修改时间", "状态", "清单哈希"
    };

    list_ = new QTreeWidget(central_);

    TuneTree(list_, ftitles, fcFileColumns);

    list_->setColumnWidth(fcName, 220);
    list_->header()->setSectionResizeMode(fcName, QHeaderView::Interactive);
    list_->header()->setSectionResizeMode(fcMark, QHeaderView::ResizeToContents);
    list_->setSortingEnabled(true);
    list_->sortByColumn(fcMark, Qt::AscendingOrder);

    path_label_ = new QLabel(QStringLiteral("未打开工作区"), central_);

    path_label_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    path_label_->setMinimumWidth(160);

    filter_ = new QLineEdit(central_);

    filter_->setPlaceholderText(QStringLiteral("文件名 / 逻辑路径 / AssetID"));
    filter_->setClearButtonEnabled(true);
    filter_->setMaximumWidth(240);

    recurse_   = new QCheckBox(QStringLiteral("递归"), central_);
    diff_only_ = new QCheckBox(QStringLiteral("仅看差异"), central_);

    recurse_->setToolTip(QStringLiteral("列出当前目录下全部后代文件（红行也从清单反查到这里）"));
    diff_only_->setToolTip(QStringLiteral("隐藏「已收录」和「非资产」的行"));

    QObject::connect(filter_, &QLineEdit::textChanged, this, &MainWindow::OnFilterChanged);
    QObject::connect(recurse_, &QCheckBox::toggled, this,
                     [this](bool) { ReloadFileList(); });
    QObject::connect(diff_only_, &QCheckBox::toggled, this,
                     [this](bool) { ApplyListFilter(); });
    QObject::connect(list_, &QTreeWidget::itemActivated, this, &MainWindow::OnListActivated);
    QObject::connect(list_, &QTreeWidget::customContextMenuRequested,
                     this, &MainWindow::OnListContextMenu);
}

void MainWindow::BuildLogPanel()
{
    log_panel_ = new QGroupBox(QStringLiteral("日志（工具输出 + 每一条差异）"), central_);

    QVBoxLayout *lay = new QVBoxLayout(log_panel_);

    log_view_ = new QPlainTextEdit(log_panel_);

    log_view_->setReadOnly(true);
    log_view_->setMaximumBlockCount(20000);
    log_view_->setLineWrapMode(QPlainTextEdit::NoWrap);
    log_view_->setUndoRedoEnabled(false);

    QPushButton *clear = new QPushButton(QStringLiteral("清空"), log_panel_);

    clear->setMaximumWidth(64);

    QObject::connect(clear, &QPushButton::clicked, this, &MainWindow::OnClearLog);

    QHBoxLayout *row = new QHBoxLayout();

    row->setContentsMargins(0, 0, 0, 0);
    row->addWidget(log_view_, 1);
    row->addWidget(clear, 0, Qt::AlignTop);

    lay->addLayout(row);
}

void MainWindow::BuildToolBar()
{
    QToolBar *bar = addToolBar(QStringLiteral("主工具栏"));

    bar->setMovable(false);
    bar->setToolButtonStyle(Qt::ToolButtonTextOnly);

    auto Add = [&](QAction *&action, const QString &text, const QString &tip,
                   void (MainWindow::*slot)())
    {
        action = new QAction(text, this);

        if (!tip.isEmpty())
            action->setToolTip(tip);

        connect(action, &QAction::triggered, this, slot);

        bar->addAction(action);
    };

    Add(act_open_, QStringLiteral("打开工作区"),
        QStringLiteral("选择含 asset_mount.toml 的目录"), &MainWindow::OnOpenWorkspace);
    Add(act_refresh_, QStringLiteral("刷新"),
        QStringLiteral("重读挂载表与目录状态"), &MainWindow::OnRefresh);

    bar->addSeparator();

    Add(act_check_, QStringLiteral("检查"),
        QStringLiteral("扫描并与清单双向对拍，只报差异，绝不写盘"), &MainWindow::OnCheckSelected);
    Add(act_apply_, QStringLiteral("更新"),
        QStringLiteral("把差异写回 .asset_manifest.toml"), &MainWindow::OnApplySelected);
    Add(act_pack_, QStringLiteral("打包"),
        QStringLiteral("更新之外再把 AssetID 注入源文件（会改动源文件）"), &MainWindow::OnPackSelected);
    Add(act_all_, QStringLiteral("一键更新全部"),
        QStringLiteral("对所有可写包执行更新"), &MainWindow::OnApplyAll);

    bar->addSeparator();

    Add(act_scan_, QStringLiteral("扫描未打包目录"),
        QStringLiteral("列出工作区根下没被任何包收录的目录，结果显示在 ComboBox 的「未打包目录」里"),
        &MainWindow::OnScanUnmanaged);
}

void MainWindow::BuildOptionsBar()
{
    QToolBar *bar = addToolBar(QStringLiteral("选项"));

    bar->setMovable(false);

    QWidget *holder = new QWidget(bar);

    QHBoxLayout *lay = new QHBoxLayout(holder);

    lay->setContentsMargins(4, 2, 4, 2);
    lay->setSpacing(10);

    algo_box_  = new QComboBox(holder);
    force_box_ = new QCheckBox(QStringLiteral("忽略 only_read"), holder);
    id_box_    = new QCheckBox(QStringLiteral("注入 AssetID"), holder);

    algo_box_->setMaximumWidth(180);

    force_box_->setToolTip(QStringLiteral("默认跳过 only_read 的挂载项；勾上后仍会跳过 locked 条目。"));
    id_box_->setToolTip(QStringLiteral("「更新」时顺手把 AssetID 写进源文件（等价于工具栏的「打包」）。"));

    QObject::connect(algo_box_, &QComboBox::currentTextChanged, this, &MainWindow::OnAlgorithmChanged);
    QObject::connect(force_box_, &QCheckBox::toggled, this,
                     [this](bool on)
                     {
                         model_.SetForceWritable(on);
                         AppendLog(QStringLiteral("忽略 only_read：%1").arg(on ? QStringLiteral("是")
                                                                               : QStringLiteral("否")));
                     });
    QObject::connect(id_box_, &QCheckBox::toggled, this,
                     [this](bool on)
                     {
                         model_.SetInjectID(on);
                         AppendLog(QStringLiteral("注入 AssetID：%1").arg(on ? QStringLiteral("是")
                                                                            : QStringLiteral("否")));
                     });

    lay->addWidget(new QLabel(QStringLiteral("哈希算法"), holder));
    lay->addWidget(algo_box_);
    lay->addWidget(force_box_);
    lay->addWidget(id_box_);
    lay->addWidget(new QLabel(
        QStringLiteral("颜色：绿=已收录  蓝=待更新  橙=未收录  红=清单有盘上没  灰=非资产"), holder));
    lay->addStretch(1);

    bar->addWidget(holder);
}

void MainWindow::RebuildAlgorithmCombo()
{
    if (!algo_box_)
        return;

    const QString keep = algo_box_->currentText();

    algo_box_->blockSignals(true);
    algo_box_->clear();

    // 第 0 项 = 不覆盖：让内核用清单里声明的算法（缺省 XXH3-128）
    algo_box_->addItem(QStringLiteral("（沿用清单声明）"));

    ForEachAlgorithm(
        [&](util::hash::Algorithm algo)
        {
            algo_box_->addItem(QFromAnsi(CanonicalAlgorithmName(algo)));
        });

    int idx = keep.isEmpty() ? 0 : algo_box_->findText(keep);

    if (idx < 0)
        idx = algo_box_->findText(QFromAnsi(model_.GetAlgorithm()));

    algo_box_->setCurrentIndex((idx < 0) ? 0 : idx);
    algo_box_->blockSignals(false);
}

//────────────────────────────────────────────────────────────────────────
// 视图选择与路径解析
//────────────────────────────────────────────────────────────────────────

int MainWindow::CurrentPackIndex() const
{
    return view_pack_;
}

OSString MainWindow::ResolveViewDir(const QString &rel) const
{
    const PackInfo *info = (view_pack_ >= 0) ? model_.GetPack(view_pack_) : nullptr;

    // 未打包视图没有包根，直接以工作区为根；包视图用挂载项的目录（可能是工作区相对路径）。
    const OSString root = info ? model_.ResolveDir(info->dir) : model_.GetWorkspace();

    if (rel.isEmpty())
        return root;

    return filesystem::JoinPathWithFilename(root,
        ToOSString(QDir::toNativeSeparators(rel).toUtf8().constData()));
}

QString MainWindow::CurrentNodeRel() const
{
    QTreeWidgetItem *it = tree_ ? tree_->currentItem() : nullptr;

    return it ? it->data(tcName, roleRel).toString() : QString();
}

void MainWindow::ReloadPackCombo()
{
    if (!pack_box_)
        return;

    const int keep = view_pack_;

    pack_box_->blockSignals(true);
    pack_box_->clear();

    const int count = model_.GetPackCount();

    for (int i = 0; i < count; ++i)
    {
        const PackInfo *info = model_.GetPack(i);

        if (!info)
            continue;

        const int row = pack_box_->count();

        pack_box_->addItem(QFromAnsi(info->name) + QStringLiteral("  [") +
                           QString::fromUtf8(info->StateText()) + QStringLiteral("]"), i);

        QString tip;

        tip += QStringLiteral("目录：%1\n").arg(QFromOs(model_.ResolveDir(info->dir)));

        if (!info->note.IsEmpty())
            tip += QStringLiteral("说明：%1\n").arg(QFromAnsi(info->note));

        tip += QStringLiteral("文件 %1 · 差异 %2")
                   .arg(info->file_count)
                   .arg(info->diff.FormatOneLine().IsEmpty()
                            ? QStringLiteral("无")
                            : QFromAnsi(info->diff.FormatOneLine()));

        pack_box_->setItemData(row, tip, Qt::ToolTipRole);
    }

    // 「未打包目录」永远放最后：它是视图而不是包，选不中也不该影响包下标。
    const int un = pack_box_->count();

    pack_box_->addItem(QStringLiteral("（未打包目录）"), -1);
    pack_box_->setItemData(un,
        QStringLiteral("扫描工作区根下没被任何挂载项收录的目录。先点工具栏「扫描未打包目录」。"),
        Qt::ToolTipRole);

    int sel = pack_box_->findData(keep);

    if (sel < 0)
        sel = (count > 0) ? 0 : pack_box_->findData(-1);

    pack_box_->setCurrentIndex((sel < 0) ? 0 : sel);
    pack_box_->setEnabled(count > 0);
    pack_box_->blockSignals(false);

    view_pack_ = pack_box_->itemData(pack_box_->currentIndex()).toInt();
}

void MainWindow::ReloadView()
{
    if (view_pack_ == -2)
    {
        tree_->clear();
        list_->clear();
        UpdatePathLabel();
        UpdatePackActionEnabled();
        return;
    }

    ReloadTree();
    ReloadFileList();
    UpdatePackActionEnabled();
}

//────────────────────────────────────────────────────────────────────────
// 目录树
//────────────────────────────────────────────────────────────────────────

void MainWindow::AppendDirNodes(QTreeWidgetItem *node, const AnsiString &parent_rel)
{
    if (!node)
        return;

    for (int i = 0; i < dirs_.GetCount(); ++i)
    {
        const PackDirItem *d = dirs_[i];

        if (!d)
            continue;

        QTreeWidgetItem *item = new QTreeWidgetItem(node);
        const QString    badge = DirBadgeText(d->stat);

        item->setText(tcName, QFromAnsi(d->name));
        item->setText(tcFiles, QString::number(d->stat.files));
        item->setText(tcAssets, QString::number(d->stat.assets));
        item->setText(tcDiff, badge);

        item->setData(tcName, roleRel, QFromAnsi(d->rel));
        item->setData(tcName, roleAbs,
                      QDir::toNativeSeparators(QFromOs(ResolveViewDir(QFromAnsi(d->rel)))));
        item->setData(tcName, roleLoaded, 0);

        item->setToolTip(tcName, QStringLiteral("本级文件 %1 · 资产 %2 · 待更新 %3 · 未收录 %4\n%5")
                                     .arg(d->stat.files)
                                     .arg(d->stat.assets)
                                     .arg(d->stat.changed)
                                     .arg(d->stat.unlisted)
                                     .arg(item->data(tcName, roleAbs).toString()));

        // 整层没有资产就淡一点，一眼能看出「这目录跟资源包无关」
        if (d->stat.assets <= 0)
        {
            for (int c = 0; c < tcTreeColumns; ++c)
                item->setForeground(c, QColor(130, 130, 130));
        }
        else if (!badge.isEmpty())
        {
            item->setForeground(tcDiff, badge.startsWith(QLatin1Char('!'))
                                            ? QColor(204, 122, 0) : QColor(0, 128, 0));
        }

        // 内核只在 sub_depth>=2 时才填 stat.dirs，所以这里靠它决定要不要给展开箭头，
        // 省掉「点开才发现没有子目录」的空转。
        item->setChildIndicatorPolicy((d->stat.dirs > 0) ? QTreeWidgetItem::ShowIndicator
                                                        : QTreeWidgetItem::DontShowIndicator);
    }

    (void)parent_rel;
}

void MainWindow::FillTreeChildren(QTreeWidgetItem *node)
{
    if (!node)
        return;

    if (node->data(tcName, roleUnmanaged).toInt() == 1)
        return;

    if (node->data(tcName, roleLoaded).toInt() == 1)
        return;

    node->setData(tcName, roleLoaded, 1);

    const QString rel = node->data(tcName, roleRel).toString();
    const OSString dir = ResolveViewDir(rel);
    const OSString root = ResolveViewDir(QString());

    AnsiString error;

    dirs_.Clear();
    files_.Clear();

    if (!model_.ListDirectory(root, dir, dirs_, files_, kBadgeDepth, false, &error))
    {
        AppendLog(QStringLiteral("  [!!] 列目录失败：%1").arg(QFromAnsi(error)));
        return;
    }

    AppendDirNodes(node, AnsiString());
}

void MainWindow::ReloadTree()
{
    if (!tree_)
        return;

    tree_->setUpdatesEnabled(false);
    tree_->clear();

    dirs_.Clear();
    files_.Clear();

    const OSString root = ResolveViewDir(QString());

    QTreeWidgetItem *top = new QTreeWidgetItem(tree_);

    top->setData(tcName, roleRel, QString());
    top->setData(tcName, roleAbs, QDir::toNativeSeparators(QFromOs(root)));
    top->setData(tcName, roleLoaded, 1);

    if (view_pack_ == -1)
    {
        // 未打包目录视图：树里只放扫描结果，一层，不展开
        top->setText(tcName, QStringLiteral("工作区（未打包目录）"));
        top->setToolTip(tcName, QStringLiteral("这些目录没被任何挂载项收录。右键可登记成资源包。"));

        if (unmanaged_.GetCount() <= 0)
            AppendLog(QStringLiteral("「未打包目录」是空的：先点工具栏「扫描未打包目录」。"));

        for (int i = 0; i < unmanaged_.GetCount(); ++i)
        {
            const UnmanagedDir *u = unmanaged_[i];

            if (!u)
                continue;

            QTreeWidgetItem *item = new QTreeWidgetItem(top);

            item->setText(tcName, QFromAnsi(u->rel));
            item->setText(tcFiles, QString::number(u->file_count));
            item->setText(tcAssets, HumanSize(u->total_size));
            item->setText(tcDiff, u->has_manifest ? QStringLiteral("有清单")
                                                  : (u->looks_asset ? QStringLiteral("像资产")
                                                                    : QString()));

            item->setData(tcName, roleRel, QFromAnsi(u->rel));
            item->setData(tcName, roleAbs,
                          QDir::toNativeSeparators(QFromOs(ResolveViewDir(QFromAnsi(u->rel)))));
            item->setData(tcName, roleUnmanaged, 1);
            item->setChildIndicatorPolicy(QTreeWidgetItem::DontShowIndicator);

            if (u->inside_pack || u->nested_mount)
            {
                for (int c = 0; c < tcTreeColumns; ++c)
                    item->setForeground(c, QColor(204, 40, 40));

                item->setToolTip(tcName, QStringLiteral("嵌套在已有挂载项内，登记后可能与现有包冲突。\n") +
                                         QFromAnsi(u->note));
            }
            else if (u->has_manifest || u->looks_asset)
            {
                for (int c = 0; c < tcTreeColumns; ++c)
                    item->setForeground(c, QColor(204, 122, 0));

                item->setToolTip(tcName, QStringLiteral("像是资源目录，建议登记进 asset_mount.toml。\n") +
                                         QFromAnsi(u->note));
            }
            else
            {
                for (int c = 0; c < tcTreeColumns; ++c)
                    item->setForeground(c, QColor(130, 130, 130));

                if (!u->note.IsEmpty())
                    item->setToolTip(tcName, QFromAnsi(u->note));
            }
        }

        top->setExpanded(true);
        tree_->setCurrentItem(top);
        tree_->setUpdatesEnabled(true);
        UpdatePathLabel();
        return;
    }

    AnsiString error;

    if (!model_.ListDirectory(root, root, dirs_, files_, kBadgeDepth, false, &error))
    {
        top->setText(tcName, QFromOs(root) + QStringLiteral("（打不开）"));
        top->setForeground(tcName, QColor(204, 40, 40));
        top->setChildIndicatorPolicy(QTreeWidgetItem::DontShowIndicator);
        AppendLog(QStringLiteral("[!!] 打开包目录失败：%1").arg(QFromAnsi(error)));

        tree_->setCurrentItem(top);
        tree_->setUpdatesEnabled(true);
        UpdatePathLabel();
        return;
    }

    // 根节点这一行的数字只算本级：子目录各自有行，加起来会重复计数。
    int files = 0, assets = 0, changed = 0, unlisted = 0;

    for (int i = 0; i < files_.GetCount(); ++i)
    {
        const PackFileItem *f = files_[i];

        if (!f)
            continue;

        if (!f->rel.Contains('/'))
        {
            ++files;

            if (f->mark != PFM_NotAsset)
                ++assets;
            if (f->mark == PFM_Changed)
                ++changed;
            if (f->mark == PFM_Unlisted)
                ++unlisted;
        }
    }

    const PackInfo *info = model_.GetPack(view_pack_);

    top->setText(tcName, info ? QFromAnsi(info->name) : QFromOs(root));
    top->setText(tcFiles, QString::number(files));
    top->setText(tcAssets, QString::number(assets));

    // 徽章规则和子目录一致，但只按本级数字算（见上面的说明）
    const QString badge = (assets <= 0)
                              ? QString()
                              : ((changed + unlisted) > 0
                                     ? QStringLiteral("! %1").arg(changed + unlisted)
                                     : QStringLiteral("OK"));

    top->setText(tcDiff, badge);

    if (!badge.isEmpty())
        top->setForeground(tcDiff, badge.startsWith(QLatin1Char('!'))
                                       ? QColor(204, 122, 0) : QColor(0, 128, 0));

    AppendDirNodes(top, AnsiString());

    top->setExpanded(true);
    tree_->setCurrentItem(top);
    tree_->setUpdatesEnabled(true);
    UpdatePathLabel();
}

//────────────────────────────────────────────────────────────────────────
// 文件列表
//────────────────────────────────────────────────────────────────────────

void MainWindow::InsertFileRow(const PackFileItem &f)
{
    QTreeWidgetItem *it = new QTreeWidgetItem(list_);

    // rel 相对包根，绝对路径 = 包根 + rel，不用磁盘返回的长路径再算一遍
    const QString abs = QDir::toNativeSeparators(
        QFromOs(filesystem::JoinPathWithFilename(ResolveViewDir(QString()),
                                                 ToOSString(QFromAnsi(f.rel).toUtf8().constData()))));
    const QColor  col = MarkColor(f.mark);

    it->setText(fcName, QFromAnsi(f.name));
    it->setText(fcLogical, QFromAnsi(f.logical));
    it->setText(fcType, QFromAnsi(f.type));
    it->setText(fcID, QFromAnsi(f.id));
    it->setText(fcSize, (f.mark == PFM_Missing) ? QStringLiteral("-") : HumanSize(f.size));
    it->setText(fcTime, HumanMtime(f.mtime));
    it->setText(fcMark, MarkText(f.mark));
    it->setText(fcHash, QFromAnsi(f.hash));

    for (int c = 0; c < fcFileColumns; ++c)
        it->setForeground(c, col);

    it->setData(fcName, roleRel, QFromAnsi(f.rel));
    it->setData(fcName, roleAbs, abs);
    it->setData(fcName, roleMark, (int)f.mark);

    QString tip = abs;

    if (!f.logical.IsEmpty())
        tip += QStringLiteral("\n逻辑路径：%1").arg(QFromAnsi(f.logical));

    tip += QStringLiteral("\n状态：%1").arg(MarkText(f.mark));

    if (f.mark == PFM_Missing)
        tip += QStringLiteral("\n清单里有、盘上已没有；「更新」会把它从清单删掉");

    it->setToolTip(fcName, tip);
}

void MainWindow::ReloadFileList()
{
    if (!list_)
        return;

    list_->setSortingEnabled(false);
    list_->clear();

    dirs_.Clear();
    files_.Clear();

    if (view_pack_ == -2)
    {
        list_->setSortingEnabled(true);
        return;
    }

    if (view_pack_ == -1)
    {
        // 未打包视图没有文件语义（没清单可比），列表清空，看树就够
        UpdatePathLabel();
        list_->setSortingEnabled(true);
        return;
    }

    const QString  rel  = CurrentNodeRel();
    const OSString dir  = ResolveViewDir(rel);
    const OSString root = ResolveViewDir(QString());

    AnsiString error;

    if (!model_.ListDirectory(root, dir, dirs_, files_, 0, recurse_->isChecked(), &error))
    {
        AppendLog(QStringLiteral("[!!] 列文件失败：%1").arg(QFromAnsi(error)));
        UpdatePathLabel();
        list_->setSortingEnabled(true);
        return;
    }

    int listed = 0, changed = 0, unlisted = 0, missing = 0, plain = 0;

    list_->setUpdatesEnabled(false);

    for (int i = 0; i < files_.GetCount(); ++i)
    {
        const PackFileItem *f = files_[i];

        if (!f)
            continue;

        InsertFileRow(*f);

        switch (f->mark)
        {
        case PFM_Listed:   ++listed;  break;
        case PFM_Changed:  ++changed; break;
        case PFM_Unlisted: ++unlisted; break;
        case PFM_Missing:  ++missing; break;
        default:           ++plain;   break;
        }
    }

    list_->setUpdatesEnabled(true);
    list_->setSortingEnabled(true);

    ApplyListFilter();
    UpdatePathLabel();

    list_->resizeColumnToContents(fcName);
    list_->resizeColumnToContents(fcType);
    list_->resizeColumnToContents(fcMark);

    AppendLog(QStringLiteral("浏览 %1：%2 项  已收录 %3  待更新 %4  未收录 %5  缺失 %6  非资产 %7")
                  .arg(rel.isEmpty() ? QStringLiteral("/") : rel)
                  .arg(files_.GetCount())
                  .arg(listed).arg(changed).arg(unlisted).arg(missing).arg(plain));
}

void MainWindow::OnFilterChanged()
{
    ApplyListFilter();
}

void MainWindow::ApplyListFilter()
{
    if (!list_)
        return;

    const QString needle = filter_ ? filter_->text().trimmed() : QString();
    const bool    bydiff = diff_only_ && diff_only_->isChecked();

    // 带分隔符就按路径整体匹配（含磁盘绝对路径），否则按名字/逻辑路径模糊匹配
    const bool pathy = needle.contains(QLatin1Char('/')) || needle.contains(QLatin1Char('\\'));

    list_->setUpdatesEnabled(false);

    for (int i = 0; i < list_->topLevelItemCount(); ++i)
    {
        QTreeWidgetItem *it = list_->topLevelItem(i);

        if (!it)
            continue;

        bool show = true;

        if (bydiff)
        {
            const int mark = it->data(fcName, roleMark).toInt();

            show = (mark != PFM_Listed) && (mark != PFM_NotAsset);
        }

        if (show && !needle.isEmpty())
        {
            const QString abs = it->data(fcName, roleAbs).toString();

            if (pathy)
                show = abs.contains(needle, Qt::CaseInsensitive);
            else
                show = it->text(fcName).contains(needle, Qt::CaseInsensitive) ||
                       it->text(fcLogical).contains(needle, Qt::CaseInsensitive) ||
                       it->text(fcID).contains(needle, Qt::CaseInsensitive) ||
                       abs.contains(needle, Qt::CaseInsensitive);
        }

        it->setHidden(!show);
    }

    list_->setUpdatesEnabled(true);
}

//────────────────────────────────────────────────────────────────────────
// 状态显示
//────────────────────────────────────────────────────────────────────────

void MainWindow::UpdatePathLabel()
{
    if (!path_label_)
        return;

    if (view_pack_ == -2)
    {
        path_label_->setText(QStringLiteral("未打开工作区"));
        path_label_->setToolTip(QString());
        return;
    }

    const QString abs = QDir::toNativeSeparators(QFromOs(ResolveViewDir(CurrentNodeRel())));

    if (view_pack_ == -1)
    {
        path_label_->setText(abs);
        path_label_->setToolTip(QStringLiteral(
            "未打包目录视图：内容来自工具栏「扫描未打包目录」。\n在树里右键某个目录可以登记成资源包。"));
        return;
    }

    const int      idx  = view_pack_;
    const PackInfo *info = model_.GetPack(idx);

    path_label_->setText(abs + QStringLiteral("   [%1]").arg(
                             CurrentNodeRel().isEmpty() ? QStringLiteral("包根") : CurrentNodeRel()));

    if (!info)
        return;

    QString tip;

    tip += QStringLiteral("包：%1  [%2]\n").arg(QFromAnsi(info->name),
                                                QString::fromUtf8(info->StateText()));
    tip += QStringLiteral("目录：%1\n").arg(QFromOs(model_.ResolveDir(info->dir)));
    tip += QStringLiteral("文件：%1  %2\n")
               .arg(info->file_count)
               .arg(HumanSize((int64)info->total_size));

    tip += QStringLiteral("清单：%1")
               .arg(info->has_manifest ? (HumanTime(info->manifest_time) +
                                          (info->newer_than_manifest
                                               ? QStringLiteral("（有文件更新）")
                                               : QString()))
                                       : QStringLiteral("无"));

    tip += QStringLiteral("\n索引：%1\n")
               .arg(info->indexed ? QString::number(info->index_count) : QStringLiteral("未挂载"));

    if (info->only_read)
        tip += QStringLiteral("only_read：是（默认跳过写盘）\n");

    if (info->save_manifest)
        tip += QStringLiteral("save_manifest：是\n");

    if (info->algo_stale)
        tip += QStringLiteral("算法：清单 %1 / 当前 %2（不一致，写盘会整体重算）\n")
                   .arg(QFromAnsi(info->manifest_algo), QFromAnsi(info->current_algo));

    if (!info->diff.FormatOneLine().IsEmpty())
        tip += QStringLiteral("差异：%1\n").arg(QFromAnsi(info->diff.FormatOneLine()));

    if (!info->note.IsEmpty())
        tip += QStringLiteral("说明：%1\n").arg(QFromAnsi(info->note));

    path_label_->setToolTip(tip);
}

void MainWindow::SetControlsEnabled(bool enabled)
{
    QAction *acts[] = { act_refresh_, act_check_, act_apply_, act_pack_, act_all_, act_scan_ };

    for (QAction *a : acts)
    {
        if (a)
            a->setEnabled(enabled);
    }

    // 打开工作区永远可用，连不上挂载表时才更要给人留一条出路
    if (act_open_)
        act_open_->setEnabled(true);

    if (pack_box_)
        pack_box_->setEnabled(enabled);

    if (algo_box_)
        algo_box_->setEnabled(enabled);

    if (force_box_)
        force_box_->setEnabled(enabled);

    if (id_box_)
        id_box_->setEnabled(enabled);

    if (add_btn_)
        add_btn_->setEnabled(enabled);

    UpdatePackActionEnabled();
}

void MainWindow::UpdatePackActionEnabled()
{
    // 从「工作区是否已打开」重新推，而不是在现有 enabled 上打折：
    // 否则切到「未打包目录」关掉一次之后就再也打不开了。
    const bool open = !model_.GetWorkspace().IsEmpty();
    const bool one = open && (view_pack_ >= 0);

    QAction *acts[] = { act_check_, act_apply_, act_pack_ };

    for (QAction *a : acts)
    {
        if (a)
            a->setEnabled(one);
    }

    if (edit_btn_)
        edit_btn_->setEnabled(one);

    if (remove_btn_)
        remove_btn_->setEnabled(one);

    UpdateSaveButton();
}

void MainWindow::UpdateSaveButton()
{
    const bool dirty = model_.IsMountDirty();

    if (save_button_)
    {
        save_button_->setEnabled(dirty);
        save_button_->setText(dirty ? QStringLiteral("保存挂载表 *")
                                    : QStringLiteral("保存挂载表"));
    }
}

void MainWindow::AppendLog(const QString &line)
{
    if (log_view_)
        log_view_->appendPlainText(line);
}

void MainWindow::OnClearLog()
{
    if (log_view_)
        log_view_->clear();
}

//────────────────────────────────────────────────────────────────────────
// 后台任务
//────────────────────────────────────────────────────────────────────────

void MainWindow::StartWorker(PackWorker::Action action, int pack_index, bool with_id,
                             const QString &title)
{
    if (worker_)
        return;

    scanning_ = (action == PackWorker::ActionScan);

    if (scanning_)
        unmanaged_.Clear();

    worker_ = new PackWorker(&model_, action, pack_index, with_id);

    if (scanning_)
        worker_->SetUnmanagedOut(&unmanaged_);

    QObject::connect(worker_, &PackWorker::DiffArrived, this, &MainWindow::OnDiffArrived);
    QObject::connect(worker_, &PackWorker::ProgressText, this, &MainWindow::OnProgressText);
    QObject::connect(worker_, &PackWorker::FinishedOne, this, &MainWindow::OnWorkerFinishedOne);
    QObject::connect(worker_, &QThread::finished, this, &MainWindow::OnWorkerDone);

    AppendLog(QStringLiteral("── %1 ──").arg(title));

    QProgressDialog *dlg = EnsureProgressDialog();

    dlg->setLabelText(title);
    dlg->setRange(0, 0);

    // 检查不写盘，中止没意义：清空文案即隐藏取消按钮
    dlg->setCancelButtonText(action == PackWorker::ActionCheck
                                 ? QString()
                                 : QStringLiteral("中止"));

    dlg->show();
    dlg->raise();

    worker_->start();
}

QProgressDialog *MainWindow::EnsureProgressDialog()
{
    if (progress_)
        return progress_;

    progress_ = new QProgressDialog(this);

    // 模态：模型自身不加锁（见 PackManagerModel.h 顶部说明），靠界面挡住并发。
    progress_->setWindowModality(Qt::ApplicationModal);
    progress_->setAutoReset(false);
    progress_->setAutoClose(false);
    progress_->setCancelButton(nullptr);

    // Qt6 的 QProgressDialog 只有 setCancelButton(QPushButton*)，没有取按钮的接口。
    // 而无论内建还是外接按钮，点击都会走 cancel() 并发出 canceled()，
    // 所以接这个信号既省事也不会漏；这里只连一次，避免重复槽。
    QObject::connect(progress_, &QProgressDialog::canceled, this,
                     [this]() { if (worker_) worker_->RequestStop(); });

    return progress_;
}

void MainWindow::WaitWorker()
{
    if (!worker_)
        return;

    worker_->RequestStop();

    if (!worker_->wait(30000))
    {
        GLogWarning(u8"AssetPackManager: 后台任务 30 秒内未结束，放弃等待");
        return;
    }

    // Qt 对象交给事件循环回收，比在这儿裸 delete 安全（finished 可能还在队列里）
    worker_->deleteLater();
    worker_ = nullptr;
}

void MainWindow::OnDiffArrived(int pack_index, const QString &kind, const QString &path)
{
    Q_UNUSED(pack_index);

    AppendLog(QStringLiteral("  %1  %2").arg(kind, path));
}

void MainWindow::OnProgressText(const QString &text)
{
    if (progress_)
        progress_->setLabelText(text);
}

void MainWindow::OnWorkerFinishedOne(int pack_index, bool ok, const QString &message)
{
    Q_UNUSED(pack_index);

    AppendLog((ok ? QStringLiteral("  [ok] ") : QStringLiteral("  [!!] ")) + message);
}

void MainWindow::OnWorkerDone()
{
    if (progress_)
        progress_->reset();

    if (scanning_)
    {
        scanning_ = false;

        AppendLog(QStringLiteral("未打包目录：%1 个").arg(unmanaged_.GetCount()));

        // 结果只有切到「未打包目录」才看得见，直接帮用户切过去
        view_pack_ = -1;

        const int row = pack_box_ ? pack_box_->findData(-1) : -1;

        if (row >= 0)
        {
            pack_box_->blockSignals(true);
            pack_box_->setCurrentIndex(row);
            pack_box_->blockSignals(false);
        }
    }
    else
    {
        // finished 在 run() 返回后才投递到这里，此时独占访问模型是安全的
        model_.Refresh(nullptr);
    }

    if (worker_)
    {
        worker_->deleteLater();
        worker_ = nullptr;
    }

    ReloadPackCombo();
    ReloadView();
    UpdateSaveButton();

    AnsiString line;

    model_.BuildStatusLine(line);

    status_line_->setText(QFromAnsi(line));
}

//────────────────────────────────────────────────────────────────────────
// 动作：全部转成内核调用
//────────────────────────────────────────────────────────────────────────

void MainWindow::OnOpenWorkspace()
{
    const QString dir = QFileDialog::getExistingDirectory(this, QStringLiteral("选择工作区根目录"),
                                                          QFromOs(model_.GetWorkspace()));

    if (dir.isEmpty())
        return;

    AnsiString error;

    if (!OpenWorkspace(OsFromQ(dir), &error))
    {
        QMessageBox::warning(this, QStringLiteral("打开失败"), QFromAnsi(error));
        return;
    }

    SetControlsEnabled(true);
}

void MainWindow::OnRefresh()
{
    AnsiString line;

    model_.Refresh(nullptr);
    model_.BuildStatusLine(line);

    RebuildAlgorithmCombo();
    ReloadPackCombo();
    ReloadView();
    UpdateSaveButton();

    status_line_->setText(QFromAnsi(line));
    AppendLog(QStringLiteral("刷新完成：") + QFromAnsi(line));
}

void MainWindow::OnPackChanged(int index)
{
    if (!pack_box_ || (index < 0))
        return;

    const int next = pack_box_->itemData(index).toInt();

    if (next == view_pack_)
        return;

    view_pack_ = next;
    ReloadView();
}

void MainWindow::OnCheckSelected()
{
    const int idx = CurrentPackIndex();

    if (idx < 0)
    {
        QMessageBox::information(this, QStringLiteral("提示"),
                                 QStringLiteral("先在 ComboBox 里选一个资源包。"));
        return;
    }

    StartWorker(PackWorker::ActionCheck, idx, false, QStringLiteral("检查中"));
}

void MainWindow::OnApplySelected()
{
    const int idx = CurrentPackIndex();

    if (idx < 0)
        return;

    StartWorker(PackWorker::ActionApply, idx, id_box_->isChecked(), QStringLiteral("更新中"));
}

void MainWindow::OnPackSelected()
{
    const int idx = CurrentPackIndex();

    if (idx < 0)
        return;

    if (QMessageBox::question(this, QStringLiteral("打包"),
        QStringLiteral("会把 AssetID 注入包内源文件（改动源文件），确认？")) != QMessageBox::Yes)
        return;

    StartWorker(PackWorker::ActionApply, idx, true, QStringLiteral("打包（注入 AssetID）"));
}

void MainWindow::OnApplyAll()
{
    const int count = model_.GetPackCount();

    if (count <= 0)
        return;

    if (QMessageBox::question(this, QStringLiteral("一键更新"),
        QStringLiteral("将对 %1 个包执行更新并写回清单，确认？").arg(count)) != QMessageBox::Yes)
        return;

    StartWorker(PackWorker::ActionApplyAll, -1, id_box_->isChecked(),
                QStringLiteral("一键更新全部"));
}

void MainWindow::OnScanUnmanaged()
{
    StartWorker(PackWorker::ActionScan, -1, false, QStringLiteral("扫描未打包目录"));
}

void MainWindow::OnAlgorithmChanged(const QString &text)
{
    Q_UNUSED(text);

    // 第 0 项 = 不覆盖算法，把空串交给内核
    const bool keep = (algo_box_->currentIndex() <= 0);

    model_.SetAlgorithm(keep ? AnsiString() : AnsiFromQ(algo_box_->currentText()));

    AppendLog(QStringLiteral("哈希算法：") +
              (keep ? QStringLiteral("（沿用清单声明）") : algo_box_->currentText()));
}

//────────────────────────────────────────────────────────────────────────
// 树 / 列表交互
//────────────────────────────────────────────────────────────────────────

void MainWindow::OnTreeExpanded(QTreeWidgetItem *item)
{
    FillTreeChildren(item);
}

void MainWindow::OnTreeCurrentChanged()
{
    ReloadFileList();
}

void MainWindow::OnListActivated(QTreeWidgetItem *item, int column)
{
    Q_UNUSED(column);

    if (!item)
        return;

    const QString abs = item->data(fcName, roleAbs).toString();

    if (!abs.isEmpty())
        OpenInExplorer(abs);
}

void MainWindow::OpenInExplorer(const QString &abs_path)
{
    QFileInfo fi(abs_path);

    // 文件打开所在目录，目录本身直接打开
    const QString target = fi.isDir() ? abs_path : fi.absolutePath();

    if (target.isEmpty() || !QFileInfo(target).exists())
    {
        AppendLog(QStringLiteral("[!!] 路径不存在：%1").arg(abs_path));
        return;
    }

    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(target)))
    {
        AppendLog(QStringLiteral("[!!] 无法打开目录：%1").arg(target));
        return;
    }

    AppendLog(QStringLiteral("打开目录：") + target);
}

void MainWindow::CopyToClipboard(const QString &text)
{
    if (text.isEmpty())
        return;

    QApplication::clipboard()->setText(text);
}

void MainWindow::OnTreeContextMenu(const QPoint &pos)
{
    QTreeWidgetItem *item = tree_->itemAt(pos);

    if (!item)
        return;

    const QString abs  = item->data(tcName, roleAbs).toString();
    const QString name = item->data(tcName, roleRel).toString();

    QMenu menu(tree_);

    QAction *open = menu.addAction(QStringLiteral("打开所在目录"));
    QAction *copy = menu.addAction(QStringLiteral("复制路径"));

    menu.addSeparator();

    QAction *reg = nullptr;

    if (view_pack_ < 0)
        reg = menu.addAction(QStringLiteral("登记为资源包…"));

    QAction *chosen = menu.exec(tree_->viewport()->mapToGlobal(pos));

    if (!chosen)
        return;

    if (chosen == open)
        OpenInExplorer(abs);
    else if (chosen == copy)
        CopyToClipboard(name.isEmpty() ? abs : name);
    else if (reg && (chosen == reg))
        OnRegisterDir();
}

void MainWindow::OnListContextMenu(const QPoint &pos)
{
    QTreeWidgetItem *item = list_->itemAt(pos);

    if (!item)
        return;

    const QString abs = item->data(fcName, roleAbs).toString();
    const QString rel = item->data(fcName, roleRel).toString();

    QMenu menu(list_);

    QAction *open  = menu.addAction(QStringLiteral("打开所在目录"));
    QAction *copya = menu.addAction(QStringLiteral("复制完整路径"));

    menu.addSeparator();

    QAction *copyr = menu.addAction(QStringLiteral("复制逻辑路径"));
    QAction *copyi = menu.addAction(QStringLiteral("复制 AssetID"));

    copyr->setEnabled(!rel.isEmpty());
    copyi->setEnabled(!item->text(fcID).isEmpty());

    QAction *chosen = menu.exec(list_->viewport()->mapToGlobal(pos));

    if (!chosen)
        return;

    if (chosen == open)
        OpenInExplorer(abs);
    else if (chosen == copya)
        CopyToClipboard(abs);
    else if (chosen == copyr)
        CopyToClipboard(item->text(fcLogical));
    else if (chosen == copyi)
        CopyToClipboard(item->text(fcID));
}

void MainWindow::OnRegisterDir()
{
    QTreeWidgetItem *item = tree_ ? tree_->currentItem() : nullptr;

    if (!item)
    {
        QMessageBox::information(this, QStringLiteral("提示"), QStringLiteral("先在树里选中一个目录。"));
        return;
    }

    const QString rel = item->data(tcName, roleRel).toString();
    const QString abs = item->data(tcName, roleAbs).toString();

    if (rel.isEmpty())
    {
        QMessageBox::information(this, QStringLiteral("提示"),
                                 QStringLiteral("不能把工作区根本身登记成包。"));
        return;
    }

    const OSString dir = OsFromQ(abs);
    const AnsiString name = Narrow(filesystem::GetLastPathComponent(dir));

    AnsiString error;

    if (!model_.AddPack(dir, name, nullptr, &error))
    {
        QMessageBox::warning(this, QStringLiteral("登记失败"), QFromAnsi(error));
        return;
    }

    AppendLog(QStringLiteral("已登记为包：%1（尚未写入 asset_mount.toml，记得点「保存挂载表」）")
                  .arg(QFromAnsi(name)));

    view_pack_ = IndexOfPackByName(model_, name);

    if (view_pack_ < 0)
        view_pack_ = model_.GetPackCount() - 1;

    ReloadPackCombo();
    ReloadView();
    UpdateSaveButton();
}

void MainWindow::OnAddPack()
{
    const QString dir = QFileDialog::getExistingDirectory(this,
        QStringLiteral("选择要成为资源包的目录"), QFromOs(model_.GetWorkspace()));

    if (dir.isEmpty())
        return;

    const OSString abs = OsFromQ(QDir::toNativeSeparators(dir));
    const AnsiString name = Narrow(filesystem::GetLastPathComponent(abs));

    AnsiString error;

    if (!model_.AddPack(abs, name, nullptr, &error))
    {
        QMessageBox::warning(this, QStringLiteral("新建包失败"), QFromAnsi(error));
        return;
    }

    AppendLog(QStringLiteral("新建包：") + QFromAnsi(name) +
              QStringLiteral("（尚未写入 asset_mount.toml）"));

    view_pack_ = IndexOfPackByName(model_, name);

    if (view_pack_ < 0)
        view_pack_ = model_.GetPackCount() - 1;

    ReloadPackCombo();
    ReloadView();
    UpdateSaveButton();
}

void MainWindow::OnEditMount()
{
    const int idx = CurrentPackIndex();
    const PackInfo *info = (idx >= 0) ? model_.GetPack(idx) : nullptr;

    if (!info)
    {
        QMessageBox::information(this, QStringLiteral("提示"),
                                 QStringLiteral("先在 ComboBox 里选一个资源包。"));
        return;
    }

    // 按名字取记录，不按序号：包列表可能含未登记条目，与挂载表条目不同序
    MountRecord *rec = model_.GetMounts().Find(info->name);

    if (!rec)
    {
        QMessageBox::information(this, QStringLiteral("提示"),
                                 QStringLiteral("这个包不在 asset_mount.toml 里，无法编辑。"));
        return;
    }

    if (rec->locked)
    {
        QMessageBox::warning(this, QStringLiteral("不可改写"),
            QStringLiteral("该条目含无法安全重排的写法，请直接在 asset_mount.toml 里修改。"));
        return;
    }

    MountEditDialog dlg(this, rec->entry, false);

    if (dlg.exec() != QDialog::Accepted)
        return;

    MountEntry next;

    dlg.Apply(next);

    AnsiString error;

    if (!model_.UpdateMount(idx, next, &error))
    {
        QMessageBox::warning(this, QStringLiteral("修改失败"), QFromAnsi(error));
        return;
    }

    ReloadPackCombo();
    ReloadView();
    UpdateSaveButton();
}

void MainWindow::OnRemoveMount()
{
    const int idx = CurrentPackIndex();
    const PackInfo *info = (idx >= 0) ? model_.GetPack(idx) : nullptr;

    if (!info)
        return;

    if (QMessageBox::question(this, QStringLiteral("移除挂载项"),
        QStringLiteral("从 asset_mount.toml 中移除 %1？\n（不会删除磁盘上的文件）")
        .arg(QFromAnsi(info->name))) != QMessageBox::Yes)
        return;

    AnsiString error;

    if (!model_.RemoveMount(idx, &error))
    {
        QMessageBox::warning(this, QStringLiteral("移除失败"), QFromAnsi(error));
        return;
    }

    AppendLog(QStringLiteral("已移除挂载项：") + QFromAnsi(info->name));

    view_pack_ = -2;

    ReloadPackCombo();
    ReloadView();
    UpdateSaveButton();
}

void MainWindow::OnSaveMounts()
{
    if (!model_.IsMountDirty())
    {
        AppendLog(QStringLiteral("挂载表没有改动。"));
        return;
    }

    AnsiString error;

    if (!model_.SaveMounts(&error))
    {
        AppendLog(QStringLiteral("保存失败：") + QFromAnsi(error));
        QMessageBox::warning(this, QStringLiteral("保存失败"), QFromAnsi(error));
        return;
    }

    AppendLog(QStringLiteral("挂载表已保存：") + QFromOs(model_.GetMountPath()));

    // 条目顺序/路径可能变了，重读一遍让界面与表一致
    model_.Refresh(nullptr);
    ReloadPackCombo();
    ReloadView();
    UpdateSaveButton();
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (worker_)
    {
        if (QMessageBox::question(this, QStringLiteral("仍在处理"),
            QStringLiteral("后台任务还没跑完，确定退出吗？")) != QMessageBox::Yes)
        {
            event->ignore();
            return;
        }

        WaitWorker();
    }

    if (model_.IsMountDirty())
    {
        const QMessageBox::StandardButton ret = QMessageBox::question(this,
                                  QStringLiteral("未保存的改动"),
                                  QStringLiteral("挂载表有未保存的改动，现在保存吗？"),
                                  QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel);

        if (ret == QMessageBox::Cancel)
        {
            event->ignore();
            return;
        }

        if (ret == QMessageBox::Save)
        {
            AnsiString error;

            if (!model_.SaveMounts(&error))
            {
                QMessageBox::warning(this, QStringLiteral("保存失败"), QFromAnsi(error));
                event->ignore();
                return;
            }
        }
    }

    event->accept();
}

}//namespace tools
}//namespace asset
}//namespace hgl
