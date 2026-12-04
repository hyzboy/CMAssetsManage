#include<hgl/asset/SystemPath.h>

#include<unistd.h>
#include<limits.h>
#include<cstdlib>

// Note: For full Android functionality, this requires JNI context to access proper paths
// The implementation below provides basic functionality

namespace hgl::asset
{
    /*
     * 这三个静态变量由 Java/Kotlin 层通过 JNI 写入，写入方是主线程（Activity /
     * Application 的 onCreate），读取方是挂载流程所在线程。**约定：必须在挂载
     * 任何 Android 来源之前全部设好**（`AutoMountAndroidSources` 之前），此后只读。
     * 这条约定换来的是运行期零锁开销；若将来出现「挂载后再设路径」的需求，
     * 再补 `hgl::Mutex`，不要在读取侧各自加锁。
     */
    static OSString android_external_storage_path;
    static OSString android_cache_path;
    static OSString android_files_path;

    /**
     * Set Android-specific paths from Java/Kotlin layer
     * Call these from your Android Activity/Application
     *
     * 传空串等价于「撤销」：该类型随即变成不可用（见 `IsSystemPathAvailable`），
     * 挂载层会跳过它。这样 Java 层权限被拒时可以如实告知 C++ 层，而不是留一个
     * 看似有值实则无权的目录。
     */
    void SetAndroidExternalStoragePath(const OSString& path)
    {
        android_external_storage_path = path;
    }

    void SetAndroidCachePath(const OSString& path)
    {
        android_cache_path = path;
    }

    void SetAndroidFilesPath(const OSString& path)
    {
        android_files_path = path;
    }

    OSString GetSystemPath(SystemPathType type)
    {
        switch(type)
        {
            case SystemPathType::Executable:
            {
                // On Android, read the executable path from /proc/self/exe
                char buffer[PATH_MAX];
                ssize_t len = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
                if(len != -1)
                {
                    buffer[len] = '\0';
                    OSString path(buffer);
                    // Remove executable filename to get directory
                    int pos = path.FindRightChar('/');
                    if(pos > 0)
                        return path.SubString(0, pos);
                    return path;
                }
                return OSString();
            }

            case SystemPathType::PrivateAssets:
            {
                // Android assets are accessed through AssetManager
                // Return "assets" as a marker - actual access requires AssetManager
                return OSString("assets");
            }

            case SystemPathType::ExternalAssets:
            {
                // External storage path (should be set from Java layer)
                if(!android_external_storage_path.IsEmpty())
                    return android_external_storage_path;

                // Fallback: try to construct default path
                // Note: This may not work on all Android versions
                const char* external = std::getenv("EXTERNAL_STORAGE");
                if(external && external[0] != '\0')
                {
                    return OSString(external);
                }
                return OSString("/sdcard");
            }

            case SystemPathType::AppData:
            {
                // Internal app files directory (should be set from Java layer)
                if(!android_files_path.IsEmpty())
                    return android_files_path;

                return OSString();
            }

            case SystemPathType::AppTemp:
            {
                // App cache directory (should be set from Java layer)
                if(!android_cache_path.IsEmpty())
                    return android_cache_path;

                return OSString();
            }

            case SystemPathType::AppPublic:
            case SystemPathType::Documents:
            {
                // Public documents directory
                if(!android_external_storage_path.IsEmpty())
                {
                    OSString path = android_external_storage_path;
                    path += "/Documents";
                    return path;
                }
                return OSString("/sdcard/Documents");
            }

            case SystemPathType::Music:
            {
                // Music directory
                if(!android_external_storage_path.IsEmpty())
                {
                    OSString path = android_external_storage_path;
                    path += "/Music";
                    return path;
                }
                return OSString("/sdcard/Music");
            }

            case SystemPathType::Pictures:
            {
                // Pictures directory
                if(!android_external_storage_path.IsEmpty())
                {
                    OSString path = android_external_storage_path;
                    path += "/Pictures";
                    return path;
                }
                return OSString("/sdcard/Pictures");
            }

            case SystemPathType::Videos:
            {
                // Videos directory
                if(!android_external_storage_path.IsEmpty())
                {
                    OSString path = android_external_storage_path;
                    path += "/Movies";
                    return path;
                }
                return OSString("/sdcard/Movies");
            }

            default:
                return OSString();
        }
    }

    bool IsSystemPathAvailable(SystemPathType type)
    {
        /*
         * 判据只看「Java 层有没有真的把路径交给我们」，不看 GetSystemPath() 是否非空：
         * 后者对 ExternalAssets / Documents / … 会回落到 `$EXTERNAL_STORAGE` 或
         * `/sdcard` 这类**猜测值**（Android 11+ 上基本不可读）。若据此判定「可用」，
         * 挂载层就会挂出一个空包，之后每次查找都以「资产不存在」的形式失败。
         *
         * 同理 PrivateAssets 返回的是标记串 "assets"，它只能交给 AAssetManager，
         * 对 filesystem 而言不是可用路径 —— 故返回 false，由 AndroidPackage
         * 后端单独走 AAsset。
         */
        switch(type)
        {
            case SystemPathType::Executable:
                return true;            // /proc/self/exe 在 Android 上总能读到

            case SystemPathType::PrivateAssets:
                return false;           // 标记串，非文件系统路径

            case SystemPathType::ExternalAssets:
            case SystemPathType::AppPublic:
            case SystemPathType::Documents:
            case SystemPathType::Music:
            case SystemPathType::Pictures:
            case SystemPathType::Videos:
                return !android_external_storage_path.IsEmpty();

            case SystemPathType::AppData:
                return !android_files_path.IsEmpty();

            case SystemPathType::AppTemp:
                return !android_cache_path.IsEmpty();

            default:
                return false;
        }
    }
}//namespace hgl::asset
