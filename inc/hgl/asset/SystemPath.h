#pragma once

#include<hgl/type/String.h>

namespace hgl::asset
{
    /**
     * 系统路径类型枚举
     * System path type enumeration for various application paths
     */
    enum class SystemPathType
    {
        Executable=0,           ///< 当前可执行程序路径 (Current executable program path)
        PrivateAssets,          ///< 当前程序私有资产包路径 (Private asset package path - Android: assets, Desktop: empty)
        ExternalAssets,         ///< 外部资产包路径 (External asset package path - Android: external storage, Desktop: AppData)
        AppTemp,                ///< 应用程序临时文件路径 (Application temporary files path)
        AppData,                ///< 应用程序长期文件路径 (Application long-term data path)
        AppPublic,              ///< 应用程序公开文件路径 (Application public files path - My Documents, My Files, etc.)
        Documents,              ///< 文档路径 (Documents directory)
        Music,                  ///< 音频/音乐路径 (Music/Audio directory)
        Pictures,               ///< 照片/图片路径 (Pictures/Photos directory)
        Videos,                 ///< 视频路径 (Videos directory)

        ENUM_CLASS_RANGE(Executable,Videos)
    };//enum class SystemPathType

    /**
     * 获取系统路径
     * Get system path by type
     * @param type 路径类型 (Path type)
     * @return 路径字符串，如果不支持则返回空字符串 (Path string, empty if not supported)
     *
     * @note `SystemPathType::PrivateAssets` 在 Android 上返回的是**标记串** `"assets"`
     *       而不是可用路径：随包资源只能通过 `AAssetManager` 读取，把它交给
     *       `filesystem::*` 一定失败。需要真实可枚举/可读写的位置时，
     *       请配合 `IsSystemPathAvailable()` 与 `hgl/asset/AssetSourceAndroid.h`。
     */
    OSString GetSystemPath(SystemPathType type);

    /**
     * 判断指定路径类型在当前平台是否**真的可用**。
     *
     * 「可用」的判据是：这个类型在本平台确实存在可落地的位置，**且当前已经拿到**
     * （不是回落到 `/sdcard` 之类的猜测值，也不是上面那种仅供识别的标记串）。
     *
     * 这条判据存在的意义：挂载层用它决定「要不要为这个位置建一个后端」。
     * 挂一个并不存在的根不会立刻报错，只会让之后每一次资产查找都以
     * 「资产不存在」的形式失败 —— 比启动时明确少挂一个包难查得多。
     *
     * @param type 路径类型 (Path type)
     * @return 是否可用 (Whether available)
     */
    bool IsSystemPathAvailable(SystemPathType type);

    /**
     * Android平台专用：从Java/Kotlin层设置外部存储路径
     * Android-specific: Set external storage path from Java/Kotlin layer
     * 注意：仅在Android平台有效，其他平台此函数为空实现
     * Note: Only effective on Android platform, empty implementation on other platforms
     */
    void SetAndroidExternalStoragePath(const OSString& path);

    /**
     * Android平台专用：从Java/Kotlin层设置缓存路径
     * Android-specific: Set cache path from Java/Kotlin layer
     * 注意：仅在Android平台有效，其他平台此函数为空实现
     * Note: Only effective on Android platform, empty implementation on other platforms
     */
    void SetAndroidCachePath(const OSString& path);

    /**
     * Android平台专用：从Java/Kotlin层设置应用文件路径
     * Android-specific: Set app files path from Java/Kotlin layer
     * 注意：仅在Android平台有效，其他平台此函数为空实现
     * Note: Only effective on Android platform, empty implementation on other platforms
     */
    void SetAndroidFilesPath(const OSString& path);
}//namespace hgl::asset
