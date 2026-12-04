/**------------------------------------------------------------------------\
|  AssetPackManager —— 入口
|
|  用法：
|      AssetPackManager [工作区根目录]
|  不给参数就在当前目录往上找 asset_mount.toml，用它所在的目录当工作区。
\*------------------------------------------------------------------------*/

#include "MainWindow.h"

#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/utf.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Filename.h>
#include <hgl/filesystem/Path.h>
#include <hgl/type/String.h>

#include <QApplication>
#include <QDir>
#include <QStyle>
#include <QStyleFactory>
#include <QStringList>

using namespace hgl;
using namespace hgl::asset::tools;

/// 挂载表固定叫这个名字（与引擎 MountAssetSourcesFromToml 的默认约定一致）。
static const char *kMountFileName = "asset_mount.toml";

/**
 * 切到 Fusion 风格。
 *
 * 为什么不用平台原生风格：本工具是密集三栏（树 + 多列列表 + 日志），还要靠行前景色
 * 区分「已收录/待更新/未收录/缺失/非资产」。windowsvista 这类原生风格会按自己的主题
 * 处理 item-view 的绘制与配色，同一份代码在别的平台又是另一副样子；Fusion 是自绘的，
 * 三个平台长得一致，颜色也忠实于代码里给的值。
 *
 * 尊重 QT_STYLE_OVERRIDE：那是用户/调试时的显式选择，不抢。
 */
static void ApplyFusionStyle(QApplication &app)
{
    if (qEnvironmentVariableIsSet("QT_STYLE_OVERRIDE"))
        return;

    if (!QStyleFactory::keys().contains(QStringLiteral("Fusion")))
    {
        GLogWarning(u8"Qt 没装 Fusion 样式，沿用默认风格（可用 QT_STYLE_OVERRIDE 指定）");
        return;
    }

    app.setStyle(QStringLiteral("Fusion"));
}

/**
 * QString → OSString。
 *
 * 走 UTF-8 而不是 toStdWString：Linux 上 os_char 是 char16_t，wchar_t 路线不可移植；
 * 而 ToOSString(const char*) 约定吃 UTF-8，两端行为一致。
 */
static OSString ToOS(const QString &text)
{
    const QByteArray utf8 = text.toUtf8();

    return ToOSString(utf8.constData());
}

/**
 * 从 start 逐级向上找 asset_mount.toml，命中就把那个目录写回 inout。
 *
 * 为什么向上找而不是要求写全路径：exe 躺在 build 输出目录里，双击打开时 cwd
 * 根本不是工程根；让人每次带参数不现实。
 */
static bool FindWorkspaceRoot(OSString &inout)
{
    OSString dir = inout;

    for (int up = 0; up < 8; ++up)
    {
        if (dir.IsEmpty())
            break;

        // kMountFileName 是窄字面量：ToOSString 按 UTF-8 解释，跨平台都对
        const OSString candidate = filesystem::JoinPathWithFilename(dir, ToOSString(kMountFileName));

        if (filesystem::FileExist(candidate))
        {
            inout = dir;
            return true;
        }

        const OSString parent = filesystem::GetParentPath(dir);

        // 到根之后 GetParentPath 会原地打转，必须判停
        if (parent.IsEmpty() || (parent == dir))
            break;

        dir = parent;
    }

    return false;
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);

    QApplication::setApplicationName("AssetPackManager");

    // 在建窗口之前设，省得风格切换引起控件重排
    ApplyFusionStyle(app);

    hgl::logger::InitLogger(OS_TEXT("AssetPackManager"));

    // 参数经 Qt 取而不是用 argv：Windows 下 argv 是 ANSI(GBK)，
    // 而 ToOSString 按 UTF-8 解释，带中文的路径会直接错。
    const QStringList args = app.arguments();

    OSString workspace;

    if (args.size() > 1)
        workspace = ToOS(args.at(1));

    if (workspace.IsEmpty())
        workspace = ToOS(QDir::currentPath());

    // cwd 那一侧找不到，再试 exe 所在目录（部署包通常就放在工程旁边）
    if (!FindWorkspaceRoot(workspace))
    {
        OSString exe_dir = ToOS(app.applicationDirPath());

        if (FindWorkspaceRoot(exe_dir))
            workspace = exe_dir;
    }

    MainWindow window;

    AnsiString error;

    if (!window.OpenWorkspace(workspace, &error))
    {
        GLogError(u8"打开工作区失败：%s", error.c_str());
        return 1;
    }

    window.show();

    return app.exec();
}
