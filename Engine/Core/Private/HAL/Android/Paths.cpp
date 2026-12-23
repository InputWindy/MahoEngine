#include "../PathsInternal.h"
#include <android/native_activity.h>
#include <memory>
#include <mutex>

namespace Maho::HAL::Detail
{
namespace
{
std::mutex DirectoryLock;
std::filesystem::path FilesRoot;
std::filesystem::path CacheRoot;

std::filesystem::path CacheDirectory(ANativeActivity& activity)
{
    // android_main runs on the glue thread. ANativeActivity::env belongs to the UI thread.
    auto* vm = activity.vm;
    JNIEnv* env = nullptr;
    const int status = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (status != JNI_OK && (status != JNI_EDETACHED || vm->AttachCurrentThread(&env, nullptr) != JNI_OK))
        return {};
    const auto detach = [status](JavaVM* v) {
        if (status == JNI_EDETACHED)
            v->DetachCurrentThread();
    };
    std::unique_ptr<JavaVM, decltype(detach)> attachment(vm, detach);
    if (env->ExceptionCheck())
        return {};
    if (env->PushLocalFrame(8) != JNI_OK)
    {
        env->ExceptionClear();
        return {};
    }
    const auto pop = [](JNIEnv* e) {
        if (e->ExceptionCheck())
            e->ExceptionClear();
        e->PopLocalFrame(nullptr);
    };
    std::unique_ptr<JNIEnv, decltype(pop)> frame(env, pop);

    auto context = env->GetObjectClass(activity.clazz);
    if (!context)
        return {};
    auto getCache = env->GetMethodID(context, "getCacheDir", "()Ljava/io/File;");
    if (!getCache)
        return {};
    auto file = env->CallObjectMethod(activity.clazz, getCache);
    if (env->ExceptionCheck() || !file)
        return {};
    auto fileType = env->GetObjectClass(file);
    if (!fileType)
        return {};
    auto getPath = env->GetMethodID(fileType, "getAbsolutePath", "()Ljava/lang/String;");
    if (!getPath)
        return {};
    auto path = static_cast<jstring>(env->CallObjectMethod(file, getPath));
    if (env->ExceptionCheck() || !path)
        return {};
    const auto release = [env, path](const jchar* s) { env->ReleaseStringChars(path, s); };
    const auto size = env->GetStringLength(path);
    std::unique_ptr<const jchar, decltype(release)> text(env->GetStringChars(path, nullptr), release);
    if (!text)
        return {};
    return std::filesystem::path(std::u16string(text.get(), text.get() + size));
}
} // namespace

void InitializeAndroidPaths(ANativeActivity& activity)
{
    auto cache = CacheDirectory(activity);
    std::lock_guard guard(DirectoryLock);
    FilesRoot = activity.internalDataPath ? activity.internalDataPath : "";
    CacheRoot = std::move(cache);
}

std::filesystem::path GetApplicationRoot(EApplicationDirectory kind, std::error_code&)
{
    std::lock_guard guard(DirectoryLock);
    return kind == EApplicationDirectory::Cache ? CacheRoot : FilesRoot;
}
} // namespace Maho::HAL::Detail
